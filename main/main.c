#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "freertos/queue.h"
#include "driver/uart.h"
#include "esp_err.h"
#include "driver/ledc.h"
#include "driver/gpio.h"

#define LED_PIN (2) // Assuming the LED is connected to GPIO 2

#define LEDC_TIMER LEDC_TIMER_0
#define LEDC_MODE LEDC_LOW_SPEED_MODE
#define LEDC_CHANNEL LEDC_CHANNEL_0
#define LEDC_DUTY_RES LEDC_TIMER_13_BIT // 13-bit resolution (0 to 8191)
#define LEDC_FREQUENCY 5000
#define LEDC_MAX_DUTY ((1U << LEDC_DUTY_RES) - 1U)

#define UART_NUM UART_NUM_2
#define BUF_SIZE (1024)
#define TXD_PIN (17)
#define RXD_PIN (16)

#define LD2410C_FRAME_LEN 23

typedef enum
{
    LD2410C_STATE_NONE = 0,
    LD2410C_STATE_MOVING = 1,
    LD2410C_STATE_STATIONARY = 2,
    LD2410C_STATE_BOTH = 3
} ld2410c_target_state_t;


typedef struct
{
    bool valid;
    uint8_t state; // 0: None, 1: Moving, 2: Stationary, 3: Both
    uint16_t moving_dist_cm;
    uint8_t moving_energy;
    uint16_t stat_dist_cm;
    uint8_t stat_energy;
    uint16_t detect_dist_cm;
} ld2410c_target_data_t;

typedef struct
{
    uint8_t brightness;
    uint32_t duration;
} led_command_t;

static const char *ld2410c_state_to_str(uint8_t state)
{
    switch (state)
    {
    case LD2410C_STATE_MOVING:
        return "Moving";
    case LD2410C_STATE_STATIONARY:
        return "Stationary";
    case LD2410C_STATE_BOTH:
        return "Both";
    default:
        return "None";
    }
}

static const char *TAG = "MAIN_APP";

static uint32_t last_applied_duty = UINT32_MAX;


bool is_moving = false;
bool ledState = false;

static QueueHandle_t radar_state_queue = NULL;
// the queue for sending LED commands, such as turning the LED on or off
static QueueHandle_t led_command_queue = NULL;

QueueHandle_t uart_queue;

bool ld2410c_parse_frame(const uint8_t frame[LD2410C_FRAME_LEN], ld2410c_target_data_t *out);


static bool is_light_on = false;

static volatile bool abort_fade = false;
static TaskHandle_t fade_task_handle = NULL;


static void ledc_init(void)
{
    // 1. Configure the LEDC timer
    ledc_timer_config_t ledc_timer = {
        .speed_mode = LEDC_MODE,
        .duty_resolution = LEDC_DUTY_RES,
        .timer_num = LEDC_TIMER,
        .freq_hz = LEDC_FREQUENCY,
        .clk_cfg = LEDC_AUTO_CLK};
    ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

    // 2. Configure the LEDC channel
    ledc_channel_config_t ledc_channel = {
        .speed_mode = LEDC_MODE,
        .channel = LEDC_CHANNEL,
        .timer_sel = LEDC_TIMER,
        .intr_type = LEDC_INTR_DISABLE,
        .gpio_num = LED_PIN,
        .duty = 0, // Start off (0% duty cycle)
        .hpoint = 0};
    ESP_ERROR_CHECK(ledc_channel_config(&ledc_channel));
    ESP_ERROR_CHECK(ledc_fade_func_install(0));
}

void ld2410cSetup(void)
{
    const int uart_buffer_size = (BUF_SIZE * 2);

    uart_config_t uart_config = {
        .baud_rate = 256000,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(uart_driver_install(UART_NUM, uart_buffer_size, uart_buffer_size, 10, &uart_queue, 0));
    ESP_ERROR_CHECK(uart_param_config(UART_NUM, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(UART_NUM, TXD_PIN, RXD_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
}

void ld2410c_log_data(const ld2410c_target_data_t *d)
{
    if (d == NULL || !d->valid)
    {
        return;
    }

    ESP_LOGI(TAG, "State: %-10s | Move: %4dcm (E:%3d) | Stat: %4dcm (E:%3d) | Detect: %4dcm",
             ld2410c_state_to_str(d->state),
             d->moving_dist_cm, d->moving_energy,
             d->stat_dist_cm, d->stat_energy,
             d->detect_dist_cm);
}

void ld2410cEventTask(void *pvParameter)
{
    (void)pvParameter;

    uint8_t data[BUF_SIZE];
    uint8_t frame_buf[LD2410C_FRAME_LEN] = {0};
    ld2410c_target_data_t parsed;

    for (;;)
    {
        int len = uart_read_bytes(UART_NUM, data, BUF_SIZE, pdMS_TO_TICKS(20));

        if (len > 0)
        {
            for (int i = 0; i < len; i++)
            {
                // Shift left by 1 byte and append newest byte
                for (int j = 0; j < LD2410C_FRAME_LEN - 1; j++)
                {
                    frame_buf[j] = frame_buf[j + 1];
                }
                frame_buf[LD2410C_FRAME_LEN - 1] = data[i];

                if (ld2410c_parse_frame(frame_buf, &parsed))
                {
                    ld2410c_log_data(&parsed);

                    // Send to state task; overwrite oldest unread item if queue is full
                    if (radar_state_queue != NULL &&
                        xQueueSend(radar_state_queue, &parsed, 0) != pdTRUE)
                    {
                        ld2410c_target_data_t dropped;
                        xQueueReceive(radar_state_queue, &dropped, 0);
                        xQueueSend(radar_state_queue, &parsed, 0);
                    }
                }
            }
        }
    }

    vTaskDelete(NULL);
}

// Pure parser: no hardware, logging, or RTOS dependencies (easy to unit test)
bool ld2410c_parse_frame(const uint8_t frame[LD2410C_FRAME_LEN], ld2410c_target_data_t *out)
{
    if (frame == NULL || out == NULL)
    {
        return false;
    }

    out->valid = false;

    // Check Header (F4 F3 F2 F1) and Footer (F8 F7 F6 F5)
    bool has_header = (frame[0] == 0xF4 && frame[1] == 0xF3 &&
                       frame[2] == 0xF2 && frame[3] == 0xF1);
    bool has_footer = (frame[19] == 0xF8 && frame[20] == 0xF7 &&
                       frame[21] == 0xF6 && frame[22] == 0xF5);

    if (!has_header || !has_footer)
    {
        return false;
    }

    // Verify data type is Basic Reporting Mode (0x02)
    if (frame[6] != 0x02)
    {
        return false;
    }

    out->state = frame[8];
    out->moving_dist_cm = (uint16_t)(frame[9] | (frame[10] << 8));
    out->moving_energy = frame[11];
    out->stat_dist_cm = (uint16_t)(frame[12] | (frame[13] << 8));
    out->stat_energy = frame[14];
    out->detect_dist_cm = (uint16_t)(frame[15] | (frame[16] << 8));
    out->valid = true;

    return true;
}



void updateLedStateTask(void *pvParameter)
{
    (void)pvParameter;
    // movement is detected when the moving energy exceeds a certain threshold
    //  Update the LED state based on the current movement detection status
    // once movement is not detected, strictly movement, enter a cooldown period before turning off the LED
    // keep track of the cooldown, how long its been since movement was last detected
    // once the cooldown period has elapsed, turn dim the LED off
    // if movement is detected again during the cooldown, reset the cooldown timer
    // if led is already on, do not change its state
    // if led is dimming, and movement is detected, immediately turn the LED back on

    // state changes
    // idle to triggered_lit: movement detected, command to LED Task, Full, fast ramp up
    // triggered_lit to dimming: no movement detected for 5 sec, command to led task, 0 over 15s
    // dimming to triggered_lit: movement detected, command to LED Task, Full, fast ramp up from whatever the led is at
    // dimming to idle: 15 seoncd of dimming, none
    //  triggered_lit stays triggered_lit as long as movement is detected

    ld2410c_target_data_t rx_data;

    // movement is detected when the moving energy exceeds a certain threshold
    const uint8_t MOVING_ENERGY_THRESHOLD = 85;
   
    led_command_t led_command = {0};
   

    TickType_t last_movement_time = xTaskGetTickCount();
    bool dim_triggered = false;

    for (;;)
    {
        BaseType_t got_msg = (radar_state_queue != NULL)
                                 ? xQueueReceive(radar_state_queue, &rx_data, pdMS_TO_TICKS(100))
                                 : pdFALSE;

        TickType_t now = xTaskGetTickCount();

        if (got_msg == pdTRUE && rx_data.valid)
        {
            if (rx_data.moving_energy >= MOVING_ENERGY_THRESHOLD)
            {
                last_movement_time = now;
                dim_triggered = false;

                led_command.brightness = 255;
                led_command.duration = 0;
                xQueueSend(led_command_queue, &led_command, 0);
            }
        }

        if (!dim_triggered && ((now - last_movement_time) > pdMS_TO_TICKS(5000)))
        {
            dim_triggered = true;
            led_command.brightness = 0;
            led_command.duration = 15000U;
            xQueueSend(led_command_queue, &led_command, 0);
        }
    }
}

static uint32_t brightness_to_duty(uint8_t brightness, uint32_t max_duty)
{
    return ((uint32_t)brightness * max_duty) / 255U;
}

static void apply_duty(uint32_t duty)
{
    if (duty == last_applied_duty) {
        return;
    }
    last_applied_duty = duty;
    ledc_set_duty(LEDC_MODE, LEDC_CHANNEL, duty);
    ledc_update_duty(LEDC_MODE, LEDC_CHANNEL);
}

void ledControlTask(void *pvParameter)
{
    (void)pvParameter;

    led_command_t cmd;
    uint32_t current_duty = 0;
    bool has_pending_cmd = false;

    apply_duty(current_duty);

    for (;;)
    {
        if (!has_pending_cmd)
        {
            if (led_command_queue == NULL ||
                xQueueReceive(led_command_queue, &cmd, portMAX_DELAY) != pdTRUE)
            {
                continue;
            }
        }
        has_pending_cmd = false;

        uint32_t target_duty = brightness_to_duty(cmd.brightness, LEDC_MAX_DUTY);

        if (cmd.duration == 0)
        {
            current_duty = target_duty;
            apply_duty(current_duty);
            continue;
        }

        const uint32_t step_ms = 50U;
        uint32_t steps = cmd.duration / step_ms;
        if (steps == 0)
        {
            steps = 1;
        }
        uint32_t delay_ms = cmd.duration / steps;
        if (delay_ms == 0)
        {
            delay_ms = 1;
        }

        int32_t start_duty = (int32_t)current_duty;
        int32_t end_duty = (int32_t)target_duty;

        for (uint32_t i = 1; i <= steps; i++)
        {
            int32_t next_duty = start_duty +
                (((end_duty - start_duty) * (int32_t)i) / (int32_t)steps);
            current_duty = (uint32_t)next_duty;
            apply_duty(current_duty);

            led_command_t incoming;
            if (xQueueReceive(led_command_queue, &incoming, pdMS_TO_TICKS(delay_ms)) == pdTRUE)
            {
                cmd = incoming;
                has_pending_cmd = true;
                break;
            }
        }
    }
}


void ld2410cStartTasks(void)
{
    if (radar_state_queue == NULL)
    {
        radar_state_queue = xQueueCreate(10, sizeof(ld2410c_target_data_t));
        configASSERT(radar_state_queue != NULL);
    }
    if (led_command_queue == NULL)
    {
        led_command_queue = xQueueCreate(10, sizeof(led_command_t));
        configASSERT(led_command_queue != NULL);
    }

    xTaskCreate(ld2410cEventTask, "ld2410c_uart_task", 4096, NULL, 5, NULL);
    //xTaskCreate(stateControlTask, "state_ctrl_task", 4096, NULL, 5, NULL);
    xTaskCreate(updateLedStateTask, "update_led_state_task", 4096, NULL, 5, NULL);
    xTaskCreate(ledControlTask, "led_ctrl_task", 4096, NULL, 5, NULL);
}

void app_main(void)
{
    ESP_LOGI(TAG, "Application Starting up...");
    ld2410cSetup();
    ledc_init();
   
    ld2410cStartTasks();
}
