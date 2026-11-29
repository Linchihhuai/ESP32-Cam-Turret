// Servo commands, controller ownership, motion limits, and WebSocket notices.
#include "web_ui_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "servo.h"

#define REQUEST_BODY_MAX_LENGTH 64
#define AXIS_MAX_RUN_MS 10000
#define TIMER_COMMAND_WAIT_MS 10
#define COMMAND_MIN_PERCENT -100
#define COMMAND_MAX_PERCENT 100
#define TILT_MIN_PERCENT -50
#define TILT_MAX_PERCENT 50
static const char *TAG = "turret_web";
static httpd_handle_t server;
// HTTP and timer tasks share this state; access it with the mutex held.
static SemaphoreHandle_t control_mutex;
// Socket descriptor of the controlling browser; -1 means no controller.
static int controller_fd = -1;
// Incremented on takeover/disconnect so queued notices can reject old sessions.
static uint32_t controller_generation;
typedef struct
{
    const char *name;
    bool positional;
    // Function pointer: selects the PWM output without duplicating control logic.
    esp_err_t (*set_angle)(int);
    // Base: speed/direction. Tilt: target position. This is not measured feedback.
    int command_percent;
    // Only continuous-rotation axes use a motion timeout.
    TimerHandle_t timer;
    bool running;
    TickType_t started_at;
    uint32_t generation; // Reject notices from an earlier motion command.
} axis_control_t;

static axis_control_t axes[] = {
    {.name = "base", .set_angle = servo_set_angle_percent},
    {.name = "tilt", .positional = true, .set_angle = servo_set_tilt_angle_percent},
};
#define AXIS_COUNT (sizeof(axes) / sizeof(axes[0]))

// Call with control_mutex held; never hold it while sending network data.
static esp_err_t stop_axis_locked(axis_control_t *axis)
{
    // A positional servo stops advancing by retaining its last PWM target.
    if (axis->positional)
    {
        return ESP_OK;
    }
    const esp_err_t err = axis->set_angle(0);
    if (err == ESP_OK)
    {
        axis->command_percent = 0;
    }
    axis->running = false;
    axis->generation++;
    if (xTimerStop(axis->timer, pdMS_TO_TICKS(TIMER_COMMAND_WAIT_MS)) != pdPASS)
    {
        ESP_LOGW(TAG, "Could not cancel inactive axis motion limit timer");
    }
    return err;
}

static esp_err_t stop_all_locked(void)
{
    esp_err_t result = ESP_OK;
    for (size_t i = 0; i < AXIS_COUNT; i++)
    {
        const esp_err_t err = stop_axis_locked(&axes[i]);
        if (err != ESP_OK)
        {
            result = err;
        }
    }
    return result;
}

typedef struct
{
    axis_control_t *axis;
    int fd;
    uint32_t generation;
} axis_limit_notice_t;

// Queued on the HTTP server task; owns and frees the allocated notice.
static void notify_axis_limit(void *arg)
{
    axis_limit_notice_t *notice = arg;
    xSemaphoreTake(control_mutex, portMAX_DELAY);
    const bool current =
        controller_fd == notice->fd && notice->axis->generation == notice->generation;
    xSemaphoreGive(control_mutex);
    if (current && httpd_ws_get_fd_info(server, notice->fd) == HTTPD_WS_CLIENT_WEBSOCKET)
    {
        char message[96];
        snprintf(message, sizeof(message),
                 "{\"axis\":\"%s\",\"angle_percent\":0,\"reason\":\"motion_limit\"}",
                 notice->axis->name);
        httpd_ws_frame_t frame = {
            .type = HTTPD_WS_TYPE_TEXT,
            .payload = (uint8_t *)message,
            .len = strlen(message),
        };
        if (httpd_ws_send_frame_async(server, notice->fd, &frame) != ESP_OK)
        {
            httpd_sess_trigger_close(server, notice->fd);
        }
    }
    free(notice);
}

// Called by the FreeRTOS timer task, not the HTTP server task.
static void axis_command_timeout_callback(TimerHandle_t timer)
{
    axis_control_t *axis = pvTimerGetTimerID(timer);
    xSemaphoreTake(control_mutex, portMAX_DELAY);
    // Ignore an old expiry if a newer press has already armed a fresh limit.
    if (!axis->running ||
        (TickType_t)(xTaskGetTickCount() - axis->started_at) < pdMS_TO_TICKS(AXIS_MAX_RUN_MS))
    {
        xSemaphoreGive(control_mutex);
        return;
    }
    const esp_err_t err = axis->set_angle(0);
    if (err == ESP_OK)
    {
        axis->command_percent = 0;
    }
    axis->running = false;
    axis->generation++;
    const int fd = controller_fd;
    const uint32_t generation = axis->generation;
    xSemaphoreGive(control_mutex);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to stop %s at motion limit: %s", axis->name, esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "%s stopped at 10-second motion limit; release and press again", axis->name);
    if (fd >= 0)
    {
        axis_limit_notice_t *notice = malloc(sizeof(*notice));
        if (notice != NULL)
        {
            *notice = (axis_limit_notice_t){.axis = axis, .fd = fd, .generation = generation};
            if (httpd_queue_work(server, notify_axis_limit, notice) != ESP_OK)
            {
                free(notice);
            }
        }
    }
}

// GET /api/servo reports commanded values, not physical shaft measurements.
esp_err_t get_servo_handler(httpd_req_t *request)
{
    xSemaphoreTake(control_mutex, portMAX_DELAY);
    const int base_angle = axes[0].command_percent;
    const int tilt_angle = axes[1].command_percent;
    xSemaphoreGive(control_mutex);

    char response[80];
    const int response_length =
        snprintf(response, sizeof(response),
                 "{\"base_angle_percent\":%d,\"tilt_angle_percent\":%d}", base_angle, tilt_angle);
    if (response_length < 0 || (size_t)response_length >= sizeof(response))
    {
        return send_error(request, "500 Internal Server Error",
                          "{\"error\":\"Failed to format base command.\"}");
    }

    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "Connection", "close");
    return finish_http_response(request, httpd_resp_send(request, response, response_length));
}

static esp_err_t send_control_message(httpd_req_t *request, const char *message)
{
    httpd_ws_frame_t frame = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)message,
        .len = strlen(message),
    };
    return httpd_ws_send_frame(request, &frame);
}

static esp_err_t send_axis_angle(httpd_req_t *request, const char *axis, int angle)
{
    char response[64];
    snprintf(response, sizeof(response), "{\"axis\":\"%s\",\"angle_percent\":%d}", axis, angle);
    return send_control_message(request, response);
}

// HTTP server close callback: release ownership and stop continuous rotation.
void control_socket_close(httpd_handle_t handle, int fd)
{
    (void)handle;
    xSemaphoreTake(control_mutex, portMAX_DELAY);
    if (controller_fd == fd)
    {
        controller_fd = -1;
        controller_generation++;
        const esp_err_t err = stop_all_locked();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Could not stop disconnected controller: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(control_mutex);
    close(fd);
}

// First /control request establishes WebSocket ownership; later requests carry commands.
static esp_err_t accept_controller(httpd_req_t *request)
{
    const int fd = httpd_req_to_sockfd(request);
    if (httpd_ws_get_fd_info(request->handle, fd) != HTTPD_WS_CLIENT_WEBSOCKET)
    {
        return send_error(request, "400 Bad Request",
                          "{\"error\":\"WebSocket connection required.\"}");
    }
    xSemaphoreTake(control_mutex, portMAX_DELAY);
    const int previous_fd = controller_fd;
    const esp_err_t err = stop_all_locked();
    controller_fd = err == ESP_OK ? fd : -1;
    controller_generation++;
    xSemaphoreGive(control_mutex);
    if (previous_fd >= 0 && previous_fd != fd)
    {
        // A replaced page must not reconnect forever and steal control back.
        const uint8_t close_message[] = {0x03, 0xf0, 'C', 'o', 'n', 't', 'r', 'o', 'l', ' ',
                                         't',  'a',  'k', 'e', 'n', ' ', 'o', 'v', 'e', 'r'};
        httpd_ws_frame_t close_frame = {
            .type = HTTPD_WS_TYPE_CLOSE,
            .payload = (uint8_t *)close_message,
            .len = sizeof(close_message),
        };
        httpd_ws_send_frame_async(server, previous_fd, &close_frame);
        httpd_sess_trigger_close(server, previous_fd);
    }
    if (err != ESP_OK)
    {
        return ESP_FAIL;
    }
    // The page reads both initial values from GET /api/servo after connecting.
    return ESP_OK;
}

// Parse only: no hardware changes, network writes, or mutex operations.
static bool parse_servo_command(const char *body, size_t length, axis_control_t **selected_axis,
                                int *command_percent)
{
    // Axis-tagged commands: base:-5 or tilt:10. Bare numbers remain base commands.
    axis_control_t *axis = &axes[0];
    const char *value = body;
    if (strncmp(value, "base:", 5) == 0)
    {
        value += 5;
    }
    else if (strncmp(value, "tilt:", 5) == 0)
    {
        axis = &axes[1];
        value += 5;
    }
    errno = 0;
    char *end = NULL;
    const long angle_percent = strtol(value, &end, 10);
    if (end == value || errno == ERANGE || end != (char *)body + length ||
        angle_percent < COMMAND_MIN_PERCENT || angle_percent > COMMAND_MAX_PERCENT)
    {
        return false;
    }

    *selected_axis = axis;
    *command_percent = (int)angle_percent;
    return true;
}

// Caller holds control_mutex. Positional targets hold; drive commands arm a timeout.
static esp_err_t apply_command_locked(axis_control_t *axis, int command_percent)
{
    esp_err_t err = ESP_OK;
    if (axis->positional)
    {
        err = axis->set_angle((int)command_percent);
        if (err == ESP_OK)
        {
            axis->command_percent = (int)command_percent;
        }
    }
    else if (command_percent == 0)
    {
        err = stop_axis_locked(axis);
    }
    else if (command_percent != axis->command_percent)
    {
        err = axis->set_angle((int)command_percent);
        if (err == ESP_OK)
        {
            axis->command_percent = (int)command_percent;
            axis->running = true;
            axis->started_at = xTaskGetTickCount();
            axis->generation++;
            if (xTimerChangePeriod(axis->timer, pdMS_TO_TICKS(AXIS_MAX_RUN_MS),
                                   pdMS_TO_TICKS(TIMER_COMMAND_WAIT_MS)) != pdPASS)
            {
                stop_axis_locked(axis);
                err = ESP_FAIL;
            }
        }
    }
    return err;
}

// Called by the control HTTP server task for /control.
esp_err_t control_handler(httpd_req_t *request)
{
    if (request->method == HTTP_GET)
    {
        return accept_controller(request);
    }

    // 1. Receive one complete text message, such as "base:-5" or "tilt:20".
    httpd_ws_frame_t frame = {0};
    ESP_RETURN_ON_ERROR(httpd_ws_recv_frame(request, &frame, 0), TAG,
                        "Could not read control frame");
    if (frame.type != HTTPD_WS_TYPE_TEXT || !frame.final || frame.len == 0 ||
        frame.len > REQUEST_BODY_MAX_LENGTH)
    {
        send_control_message(request, "{\"error\":\"Expected one small angle-percent command.\"}");
        return ESP_FAIL;
    }
    uint8_t body[REQUEST_BODY_MAX_LENGTH + 1];
    frame.payload = body;
    ESP_RETURN_ON_ERROR(httpd_ws_recv_frame(request, &frame, REQUEST_BODY_MAX_LENGTH), TAG,
                        "Could not read control command");
    body[frame.len] = '\0';

    // Application heartbeat checks the control connection without moving a servo.
    if (frame.len == 4 && memcmp(body, "ping", 4) == 0)
    {
        return send_control_message(request, "{\"pong\":true}");
    }

    // 2. Validate the command before accessing shared state.
    axis_control_t *axis;
    int command_percent;
    if (!parse_servo_command((const char *)body, frame.len, &axis, &command_percent))
    {
        return send_control_message(
            request, "{\"error\":\"Angle percent must be a whole number from -100 to 100.\"}");
    }

    // 3. Verify ownership and apply the command while holding the mutex.
    xSemaphoreTake(control_mutex, portMAX_DELAY);
    if (controller_fd != httpd_req_to_sockfd(request))
    {
        xSemaphoreGive(control_mutex);
        return ESP_FAIL;
    }
    // Initial tilt travel corresponds to 1000-2000 us; calibrate for the mounting.
    if (axis->positional &&
        (command_percent < TILT_MIN_PERCENT || command_percent > TILT_MAX_PERCENT))
    {
        xSemaphoreGive(control_mutex);
        return send_control_message(request,
                                    "{\"error\":\"Tilt target must be between -50 and 50.\"}");
    }
    const esp_err_t err = apply_command_locked(axis, command_percent);
    xSemaphoreGive(control_mutex);

    // 4. Reply outside the lock: network I/O must not block the safety timer.
    if (err != ESP_OK)
    {
        return send_control_message(request, "{\"error\":\"Could not apply servo command.\"}");
    }
    return send_axis_angle(request, axis->name, command_percent);
}

esp_err_t web_servo_init(void)
{
    control_mutex = xSemaphoreCreateMutex();
    if (control_mutex == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < AXIS_COUNT; i++)
    {
        if (axes[i].positional)
        {
            continue;
        }
        axes[i].timer = xTimerCreate(axes[i].name, pdMS_TO_TICKS(AXIS_MAX_RUN_MS), pdFALSE,
                                     &axes[i], axis_command_timeout_callback);
        if (axes[i].timer == NULL)
        {
            for (size_t j = 0; j < i; j++)
            {
                if (axes[j].timer != NULL)
                {
                    xTimerDelete(axes[j].timer, 0);
                }
            }
            vSemaphoreDelete(control_mutex);
            control_mutex = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    return ESP_OK;
}

void web_servo_bind_server(httpd_handle_t handle)
{
    server = handle;
}

#if CONFIG_CAM_ENABLE
typedef struct
{
    int fd;
    uint32_t generation;
    char message[192];
} control_notice_t;

// Queued on the HTTP server task; discard messages from replaced controllers.
static void notify_control(void *arg)
{
    control_notice_t *notice = arg;
    xSemaphoreTake(control_mutex, portMAX_DELAY);
    const bool current = controller_fd == notice->fd && controller_generation == notice->generation;
    xSemaphoreGive(control_mutex);
    if (current && httpd_ws_get_fd_info(server, notice->fd) == HTTPD_WS_CLIENT_WEBSOCKET)
    {
        httpd_ws_frame_t frame = {
            .type = HTTPD_WS_TYPE_TEXT,
            .payload = (uint8_t *)notice->message,
            .len = strlen(notice->message),
        };
        if (httpd_ws_send_frame_async(server, notice->fd, &frame) != ESP_OK)
        {
            httpd_sess_trigger_close(server, notice->fd);
        }
    }
    free(notice);
}

void web_control_queue_notice(const char *message)
{
    control_notice_t *notice = malloc(sizeof(*notice));
    if (notice == NULL)
    {
        return;
    }
    xSemaphoreTake(control_mutex, portMAX_DELAY);
    notice->fd = controller_fd;
    notice->generation = controller_generation;
    xSemaphoreGive(control_mutex);
    if (notice->fd < 0)
    {
        free(notice);
        return;
    }
    snprintf(notice->message, sizeof(notice->message), "%s", message);
    if (httpd_queue_work(server, notify_control, notice) != ESP_OK)
    {
        free(notice);
    }
}
#endif
