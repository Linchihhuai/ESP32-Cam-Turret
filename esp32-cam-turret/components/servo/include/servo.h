#pragma once

#include "driver/gpio.h"
#include "esp_err.h"

esp_err_t servo_init(gpio_num_t base_gpio, gpio_num_t tilt_gpio);
esp_err_t servo_set_angle_percent(int angle_percent);
esp_err_t servo_get_angle_percent(int *angle_percent);
esp_err_t servo_set_tilt_angle_percent(int angle_percent);
