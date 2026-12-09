#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define REPORT_PERIOD_MS 2000
#define TEMPERATURE_PERIOD_MS 100
#define HUMIDITY_PERIOD_MS 50

#define HUMIDITY_HANG_ONE_IN 50
#define HUMIDITY_HANG_DURATION_MS 3000

#define SAMPLE_CAPACITY_REPORT_PERIODS 2
#define SAMPLE_CAPACITY ((REPORT_PERIOD_MS / HUMIDITY_PERIOD_MS) * SAMPLE_CAPACITY_REPORT_PERIODS)

#define PRODUCER_STACK_BYTES 1024
#define REPORT_STACK_BYTES 2048

#define PRODUCER_PRIORITY 5
#define REPORT_PRIORITY 4

#define PRODUCER_LOCK_TIMEOUT_MS 10
#define REPORT_LOCK_TIMEOUT_MS 50

#define TENTHS_PER_UNIT 10
#define PERCENT 100
#define FORMATTED_TENTHS_SIZE 16

static_assert(sizeof(StackType_t) == 1, "ESP-IDF: розмір стеку в байтах");
static_assert((REPORT_PERIOD_MS / TEMPERATURE_PERIOD_MS) * SAMPLE_CAPACITY_REPORT_PERIODS <= SAMPLE_CAPACITY,
              "буфер замалий для температури");
static_assert(SAMPLE_CAPACITY * INT16_MAX <= INT32_MAX, "сума вибірки має вміщатися в int32_t");

static const char *LOG_TAG = "weather";

typedef struct {
    const char *name;
    const char *unit;
    int16_t minimum_tenths;
    uint16_t span_tenths;
    uint32_t period_ms;
    uint32_t hang_one_in;
    uint32_t hang_duration_ms;
} sensor_description_t;

typedef struct {
    int16_t samples_tenths[SAMPLE_CAPACITY];
    uint32_t sample_count;
    uint32_t dropped_sample_count;
} sample_buffer_t;

typedef struct {
    const sensor_description_t description;
    sample_buffer_t buffer;
    SemaphoreHandle_t buffer_mutex;
    StaticSemaphore_t buffer_mutex_storage;
    TaskHandle_t task;
    StaticTask_t task_storage;
    StackType_t task_stack[PRODUCER_STACK_BYTES];
} sensor_t;

typedef struct {
    uint32_t sample_count;
    uint32_t dropped_sample_count;
    int32_t average_tenths;
    int16_t minimum_tenths;
    int16_t maximum_tenths;
} sensor_statistics_t;

static sensor_t sensors[] = {
    {.description = {.name = "temperature",
                     .unit = "C",
                     .minimum_tenths = 200,
                     .span_tenths = 100,
                     .period_ms = TEMPERATURE_PERIOD_MS}},
    {.description = {.name = "humidity",
                     .unit = "%",
                     .minimum_tenths = 400,
                     .span_tenths = 300,
                     .period_ms = HUMIDITY_PERIOD_MS,
                     .hang_one_in = HUMIDITY_HANG_ONE_IN,
                     .hang_duration_ms = HUMIDITY_HANG_DURATION_MS}},
};

#define SENSOR_COUNT (sizeof(sensors) / sizeof(sensors[0]))

static StaticTask_t report_task_storage;
static StackType_t report_task_stack[REPORT_STACK_BYTES];

static void abort_if_not_created(const void *handle, const char *object_name)
{
    if (handle == NULL) {
        ESP_LOGE(LOG_TAG, "не вдалося створити %s", object_name);
        abort();
    }
}

static int16_t read_simulated_sample_tenths(const sensor_description_t *description)
{
    return (int16_t)(description->minimum_tenths + (int32_t)(esp_random() % description->span_tenths));
}

static bool is_sensor_hanging(const sensor_description_t *description)
{
    return description->hang_one_in != 0 && esp_random() % description->hang_one_in == 0;
}

static void store_sample(sensor_t *sensor, int16_t sample_tenths, uint32_t *pending_dropped_count)
{
    if (xSemaphoreTake(sensor->buffer_mutex, pdMS_TO_TICKS(PRODUCER_LOCK_TIMEOUT_MS)) != pdTRUE) {
        (*pending_dropped_count)++;
        return;
    }

    sample_buffer_t *buffer = &sensor->buffer;
    buffer->dropped_sample_count += *pending_dropped_count;
    *pending_dropped_count = 0;

    if (buffer->sample_count < SAMPLE_CAPACITY) {
        buffer->samples_tenths[buffer->sample_count] = sample_tenths;
        buffer->sample_count++;
    } else {
        buffer->dropped_sample_count++;
    }

    xSemaphoreGive(sensor->buffer_mutex);
}

static void run_producer_task(void *parameter)
{
    sensor_t *sensor = parameter;
    const sensor_description_t *description = &sensor->description;
    const TickType_t period_ticks = pdMS_TO_TICKS(description->period_ms);
    uint32_t pending_dropped_count = 0;
    TickType_t last_wake_time = xTaskGetTickCount();

    for (;;) {
        store_sample(sensor, read_simulated_sample_tenths(description), &pending_dropped_count);

        if (is_sensor_hanging(description)) {
            vTaskDelay(pdMS_TO_TICKS(description->hang_duration_ms));
            last_wake_time = xTaskGetTickCount();
        }
        xTaskDelayUntil(&last_wake_time, period_ticks);
    }
}

static bool take_buffer_snapshot(sensor_t *sensor, sample_buffer_t *snapshot)
{
    if (xSemaphoreTake(sensor->buffer_mutex, pdMS_TO_TICKS(REPORT_LOCK_TIMEOUT_MS)) != pdTRUE) {
        return false;
    }

    *snapshot = sensor->buffer;
    sensor->buffer.sample_count = 0;
    sensor->buffer.dropped_sample_count = 0;

    xSemaphoreGive(sensor->buffer_mutex);
    return true;
}

static int32_t divide_rounded(int32_t numerator, uint32_t denominator)
{
    const int32_t half = (int32_t)(denominator / 2);
    const int32_t adjusted = (numerator >= 0) ? numerator + half : numerator - half;
    return adjusted / (int32_t)denominator;
}

static sensor_statistics_t calculate_statistics(const sample_buffer_t *snapshot)
{
    sensor_statistics_t statistics = {
        .sample_count = snapshot->sample_count,
        .dropped_sample_count = snapshot->dropped_sample_count,
        .minimum_tenths = INT16_MAX,
        .maximum_tenths = INT16_MIN,
    };
    if (snapshot->sample_count == 0) {
        return statistics;
    }

    int32_t sum_tenths = 0;
    for (uint32_t sample_index = 0; sample_index < snapshot->sample_count; sample_index++) {
        const int16_t sample_tenths = snapshot->samples_tenths[sample_index];
        sum_tenths += sample_tenths;
        if (sample_tenths < statistics.minimum_tenths) {
            statistics.minimum_tenths = sample_tenths;
        }
        if (sample_tenths > statistics.maximum_tenths) {
            statistics.maximum_tenths = sample_tenths;
        }
    }
    statistics.average_tenths = divide_rounded(sum_tenths, snapshot->sample_count);
    return statistics;
}

static void format_tenths(int32_t value_tenths, char *text, size_t text_size)
{
    const bool is_negative = value_tenths < 0;
    const uint32_t magnitude = is_negative ? (uint32_t)(-(int64_t)value_tenths) : (uint32_t)value_tenths;
    snprintf(text, text_size, "%s%" PRIu32 ".%" PRIu32, is_negative ? "-" : "", magnitude / TENTHS_PER_UNIT,
             magnitude % TENTHS_PER_UNIT);
}

static void log_sensor_statistics(const sensor_description_t *description, const sensor_statistics_t *statistics)
{
    if (statistics->sample_count == 0) {
        ESP_LOGW(LOG_TAG, "%-11s: no data (dropped %" PRIu32 ")", description->name,
                 statistics->dropped_sample_count);
        return;
    }

    char average_text[FORMATTED_TENTHS_SIZE];
    char minimum_text[FORMATTED_TENTHS_SIZE];
    char maximum_text[FORMATTED_TENTHS_SIZE];
    format_tenths(statistics->average_tenths, average_text, sizeof(average_text));
    format_tenths(statistics->minimum_tenths, minimum_text, sizeof(minimum_text));
    format_tenths(statistics->maximum_tenths, maximum_text, sizeof(maximum_text));

    ESP_LOGI(LOG_TAG, "%-11s: avg=%s min=%s max=%s %s n=%" PRIu32 " dropped=%" PRIu32, description->name,
             average_text, minimum_text, maximum_text, description->unit, statistics->sample_count,
             statistics->dropped_sample_count);
}

static void report_sensor(sensor_t *sensor)
{
    sample_buffer_t snapshot;
    if (!take_buffer_snapshot(sensor, &snapshot)) {
        ESP_LOGW(LOG_TAG, "%-11s: buffer busy, skipped this period", sensor->description.name);
        return;
    }
    const sensor_statistics_t statistics = calculate_statistics(&snapshot);
    log_sensor_statistics(&sensor->description, &statistics);
}

static void log_heap_usage(void)
{
    static uint32_t baseline_free_heap_bytes;
    static bool has_baseline;

    const uint32_t free_heap_bytes = esp_get_free_heap_size();
    const uint32_t minimum_free_heap_bytes = esp_get_minimum_free_heap_size();

    if (!has_baseline) {
        baseline_free_heap_bytes = free_heap_bytes;
        has_baseline = true;
    }

    if (free_heap_bytes == baseline_free_heap_bytes) {
        ESP_LOGI(LOG_TAG, "heap: free %" PRIu32 " B, min ever %" PRIu32 " B", free_heap_bytes,
                 minimum_free_heap_bytes);
    } else {
        ESP_LOGW(LOG_TAG, "heap: free %" PRIu32 " B, min ever %" PRIu32 " B, changed by %" PRId32 " B", free_heap_bytes,
                 minimum_free_heap_bytes, (int32_t)(free_heap_bytes - baseline_free_heap_bytes));
    }
}

static void log_stack_usage(const char *task_name, TaskHandle_t task, uint32_t stack_bytes)
{
    const uint32_t high_water_mark_bytes = (uint32_t)uxTaskGetStackHighWaterMark(task);
    ESP_LOGI(LOG_TAG, "stack %-11s: used %4" PRIu32 " B, HWM %4" PRIu32 " B of %4" PRIu32 " (%" PRIu32 "%% free)",
             task_name, stack_bytes - high_water_mark_bytes, high_water_mark_bytes, stack_bytes,
             high_water_mark_bytes * PERCENT / stack_bytes);
}

static void log_all_stack_usage(void)
{
    for (size_t sensor_index = 0; sensor_index < SENSOR_COUNT; sensor_index++) {
        log_stack_usage(sensors[sensor_index].description.name, sensors[sensor_index].task, PRODUCER_STACK_BYTES);
    }
    log_stack_usage("report", xTaskGetCurrentTaskHandle(), REPORT_STACK_BYTES);
}

static void run_report_task(void *parameter)
{
    (void)parameter;
    TickType_t last_wake_time = xTaskGetTickCount();

    for (;;) {
        xTaskDelayUntil(&last_wake_time, pdMS_TO_TICKS(REPORT_PERIOD_MS));

        for (size_t sensor_index = 0; sensor_index < SENSOR_COUNT; sensor_index++) {
            report_sensor(&sensors[sensor_index]);
        }
        log_heap_usage();
        log_all_stack_usage();
    }
}

static void create_sensor_mutexes(void)
{
    for (size_t sensor_index = 0; sensor_index < SENSOR_COUNT; sensor_index++) {
        sensor_t *sensor = &sensors[sensor_index];
        sensor->buffer_mutex = xSemaphoreCreateMutexStatic(&sensor->buffer_mutex_storage);
        abort_if_not_created(sensor->buffer_mutex, "buffer mutex");
    }
}

static void create_producer_tasks(void)
{
    for (size_t sensor_index = 0; sensor_index < SENSOR_COUNT; sensor_index++) {
        sensor_t *sensor = &sensors[sensor_index];
        sensor->task = xTaskCreateStatic(run_producer_task, sensor->description.name, PRODUCER_STACK_BYTES, sensor,
                                         PRODUCER_PRIORITY, sensor->task_stack, &sensor->task_storage);
        abort_if_not_created(sensor->task, sensor->description.name);
    }
}

static void create_report_task(void)
{
    const TaskHandle_t report_task = xTaskCreateStatic(run_report_task, "report", REPORT_STACK_BYTES, NULL,
                                                       REPORT_PRIORITY, report_task_stack, &report_task_storage);
    abort_if_not_created(report_task, "report");
}

void app_main(void)
{
    ESP_LOGI(LOG_TAG, "before init: free heap %" PRIu32 " B", esp_get_free_heap_size());

    create_sensor_mutexes();
    create_producer_tasks();
    create_report_task();

    ESP_LOGI(LOG_TAG, "after init:  free heap %" PRIu32 " B (static objects, heap untouched)",
             esp_get_free_heap_size());
}
