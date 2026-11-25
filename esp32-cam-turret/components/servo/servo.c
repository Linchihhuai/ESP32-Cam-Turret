#include "servo.h"

#include <stdbool.h>
#include <stdint.h>

#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define SERVO_PWM_FREQUENCY_HZ 50
#define SERVO_DUTY_RESOLUTION LEDC_TIMER_14_BIT
#define SERVO_DUTY_MAX_COUNTS 16383U
#define SERVO_MIN_ANGLE_PERCENT -100
#define SERVO_MAX_ANGLE_PERCENT 100
#define SERVO_NEUTRAL_PULSE_US 1500
#define SERVO_PULSE_US_PER_ANGLE_PERCENT 10

static bool initialized;
static int current_angle_percent;
static SemaphoreHandle_t servo_mutex;

esp_err_t servo_init(gpio_num_t base_gpio, gpio_num_t tilt_gpio)
{
    if ((base_gpio < 0 || base_gpio >= GPIO_NUM_MAX) || (tilt_gpio < 0 || tilt_gpio >= GPIO_NUM_MAX))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }

    // Configure the LEDC timer and channels for the base servos
    const ledc_timer_config_t base_timer_cbonfig = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = SERVO_DUTY_RESOLUTION,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = SERVO_PWM_FREQUENCY_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&base_timer_cbonfig);
    if (err != ESP_OK)
    {
        return err;
    }

    const ledc_channel_config_t base_channel_config = {
        .gpio_num = base_gpio,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    err = ledc_channel_config(&base_channel_config);
    if (err != ESP_OK)
    {
        return err;
    }

    servo_mutex = xSemaphoreCreateMutex();
    if (servo_mutex == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    // Configure the LEDC timer and channels for the tilt servo
    const ledc_timer_config_t tilt_timer_config = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = SERVO_DUTY_RESOLUTION,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = SERVO_PWM_FREQUENCY_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    err = ledc_timer_config(&tilt_timer_config);
    if (err != ESP_OK)
    {
        return err;
    }

    const ledc_channel_config_t tilt_channel_config = {
        .gpio_num = tilt_gpio,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_2,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    err = ledc_channel_config(&tilt_channel_config);
    if (err != ESP_OK)
    {
        return err;
    }

    initialized = true;
    current_angle_percent = 0;
    return ESP_OK;
}

static esp_err_t set_channel_angle_percent(ledc_channel_t channel, int angle_percent)
{
    if (!initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (angle_percent < SERVO_MIN_ANGLE_PERCENT || angle_percent > SERVO_MAX_ANGLE_PERCENT)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(servo_mutex, portMAX_DELAY) != pdTRUE)
    {
        return ESP_FAIL;
    }

    const uint32_t pulse_width_us = (uint32_t)(SERVO_NEUTRAL_PULSE_US +
                                               angle_percent * SERVO_PULSE_US_PER_ANGLE_PERCENT);
    const uint32_t duty = (pulse_width_us * SERVO_PWM_FREQUENCY_HZ * SERVO_DUTY_MAX_COUNTS) / 1000000U;

    esp_err_t err = ledc_set_duty(LEDC_LOW_SPEED_MODE, channel, duty);
    if (err != ESP_OK)
    {
        xSemaphoreGive(servo_mutex);
        return err;
    }
    err = ledc_update_duty(LEDC_LOW_SPEED_MODE, channel);
    if (err == ESP_OK && channel == LEDC_CHANNEL_0)
    {
        current_angle_percent = angle_percent;
    }
    xSemaphoreGive(servo_mutex);
    return err;
}

esp_err_t servo_set_angle_percent(int angle_percent)
{
    return set_channel_angle_percent(LEDC_CHANNEL_0, angle_percent);
}

esp_err_t servo_set_tilt_angle_percent(int angle_percent)
{
    return set_channel_angle_percent(LEDC_CHANNEL_2, angle_percent);
}

esp_err_t servo_get_angle_percent(int *angle_percent)
{
    if (angle_percent == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(servo_mutex, portMAX_DELAY) != pdTRUE)
    {
        return ESP_FAIL;
    }
    *angle_percent = current_angle_percent;
    xSemaphoreGive(servo_mutex);
    return ESP_OK;
}
