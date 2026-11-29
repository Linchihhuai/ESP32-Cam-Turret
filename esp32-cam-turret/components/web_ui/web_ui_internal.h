#pragma once

// Private interfaces between the three web UI implementation files.
#include <stdbool.h>
#include <stdint.h>
#include "sdkconfig.h"
#include "esp_http_server.h"

esp_err_t finish_http_response(httpd_req_t *request, esp_err_t result);
esp_err_t send_error(httpd_req_t *request, const char *status, const char *message);

// Initialize before starting HTTP; bind the handle before registering routes.
esp_err_t web_servo_init(void);
void web_servo_bind_server(httpd_handle_t handle);
esp_err_t get_servo_handler(httpd_req_t *request);
esp_err_t control_handler(httpd_req_t *request);
void control_socket_close(httpd_handle_t handle, int fd);

#if CONFIG_CAM_ENABLE
// Copies the message and queues delivery to the current controller.
void web_control_queue_notice(const char *message);
esp_err_t camera_pacing_init(void);
esp_err_t camera_stream_handler(httpd_req_t *request);
esp_err_t camera_snapshot_handler(httpd_req_t *request);
#endif
