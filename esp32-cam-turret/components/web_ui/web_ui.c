#include "web_ui.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "servo.h"

#define REQUEST_BODY_MAX_LENGTH 64
#define BASE_MAX_RUN_MS 10000
#if CONFIG_CAM_ENABLE
#include "cam.h"
#define CAMERA_HTTP_PORT 81
#define CAMERA_YIELD_US 1000
#define CAMERA_STREAM_ID_MAX 40
#define CAMERA_STREAM_BOUNDARY "turret-camera-frame"
#endif

static const char *TAG = "turret_web";
static httpd_handle_t server;
static TimerHandle_t base_command_timer;
static SemaphoreHandle_t base_control_mutex;
static int controller_fd = -1;
static uint32_t controller_generation;
static bool base_motion_running;
static TickType_t base_motion_started_at;
static uint32_t base_motion_generation;
// Positional tilt holds its last target across controller disconnects.
static int tilt_angle_percent;
#if CONFIG_CAM_ENABLE
static httpd_handle_t camera_server;
static SemaphoreHandle_t camera_frame_ready;
static esp_timer_handle_t camera_frame_timer;
#endif

extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[] asm("_binary_index_html_gz_end");
extern const uint8_t styles_css_gz_start[] asm("_binary_styles_css_gz_start");
extern const uint8_t styles_css_gz_end[] asm("_binary_styles_css_gz_end");
extern const uint8_t app_js_gz_start[] asm("_binary_app_js_gz_start");
extern const uint8_t app_js_gz_end[] asm("_binary_app_js_gz_end");
extern const uint8_t servo_js_gz_start[] asm("_binary_servo_js_gz_start");
extern const uint8_t servo_js_gz_end[] asm("_binary_servo_js_gz_end");
extern const uint8_t cam_js_gz_start[] asm("_binary_cam_js_gz_start");
extern const uint8_t cam_js_gz_end[] asm("_binary_cam_js_gz_end");
extern const uint8_t log_js_gz_start[] asm("_binary_log_js_gz_start");
extern const uint8_t log_js_gz_end[] asm("_binary_log_js_gz_end");
extern const uint8_t connection_js_gz_start[] asm("_binary_connection_js_gz_start");
extern const uint8_t connection_js_gz_end[] asm("_binary_connection_js_gz_end");

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        const esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start connecting to local Wi-Fi: %s", esp_err_to_name(err));
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = (const wifi_event_sta_disconnected_t *)event_data;
        ESP_LOGW(TAG, "Disconnected from local Wi-Fi (reason %d); retrying", event->reason);
        const esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to retry local Wi-Fi connection: %s", esp_err_to_name(err));
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Connected to local Wi-Fi; open http://" IPSTR, IP2STR(&event->ip_info.ip));
    }
}

// Short HTTP requests must not occupy the slots needed by the control socket.
static esp_err_t finish_http_response(httpd_req_t *request, esp_err_t result)
{
    if (result != ESP_OK) return result;
    return httpd_sess_trigger_close(request->handle, httpd_req_to_sockfd(request));
}

static esp_err_t send_asset(httpd_req_t *request, const uint8_t *start,
                            const uint8_t *end, const char *content_type)
{
    ESP_RETURN_ON_ERROR(httpd_resp_set_type(request, content_type),
                        TAG, "Failed to set control page content type");
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Content-Encoding", "gzip"),
                        TAG, "Failed to set control page compression header");
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Cache-Control", "no-store"),
                        TAG, "Failed to set control page cache header");
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Connection", "close"),
                        TAG, "Failed to set page connection header");
    return finish_http_response(request,
        httpd_resp_send(request, (const char *)start, (size_t)(end - start)));
}

static esp_err_t index_handler(httpd_req_t *request)
{
    return send_asset(request, index_html_gz_start, index_html_gz_end, "text/html; charset=utf-8");
}

static esp_err_t styles_handler(httpd_req_t *request)
{
    return send_asset(request, styles_css_gz_start, styles_css_gz_end, "text/css; charset=utf-8");
}

static esp_err_t script_handler(httpd_req_t *request)
{
    const struct { const char *uri; const uint8_t *start; const uint8_t *end; } scripts[] = {
        { "/app.js", app_js_gz_start, app_js_gz_end },
        { "/servo.js", servo_js_gz_start, servo_js_gz_end },
        { "/cam.js", cam_js_gz_start, cam_js_gz_end },
        { "/log.js", log_js_gz_start, log_js_gz_end },
        { "/connection.js", connection_js_gz_start, connection_js_gz_end },
    };
    const size_t path_length = strcspn(request->uri, "?");
    for (size_t i = 0; i < sizeof(scripts) / sizeof(scripts[0]); i++) {
        if (strlen(scripts[i].uri) == path_length &&
            strncmp(request->uri, scripts[i].uri, path_length) == 0) {
            return send_asset(request, scripts[i].start, scripts[i].end,
                              "application/javascript; charset=utf-8");
        }
    }
    return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "Script not found");
}

static esp_err_t send_error(httpd_req_t *request, const char *status, const char *message)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Connection", "close");
    return finish_http_response(request, httpd_resp_sendstr(request, message));
}

// Call with base_control_mutex held; never hold it while sending network data.
static esp_err_t stop_base_locked(void)
{
    const esp_err_t err = servo_set_angle_percent(0);
    base_motion_running = false;
    base_motion_generation++;
    if (xTimerStop(base_command_timer, pdMS_TO_TICKS(10)) != pdPASS) {
        ESP_LOGW(TAG, "Could not cancel inactive base motion limit timer");
    }
    return err;
}

typedef struct {
    int fd;
    uint32_t generation;
} base_limit_notice_t;

static void notify_base_limit(void *arg)
{
    base_limit_notice_t *notice = arg;
    xSemaphoreTake(base_control_mutex, portMAX_DELAY);
    const bool current = controller_fd == notice->fd &&
                         base_motion_generation == notice->generation;
    xSemaphoreGive(base_control_mutex);
    if (current && httpd_ws_get_fd_info(server, notice->fd) == HTTPD_WS_CLIENT_WEBSOCKET) {
        const char *message = "{\"angle_percent\":0,\"reason\":\"motion_limit\"}";
        httpd_ws_frame_t frame = {
            .type = HTTPD_WS_TYPE_TEXT,
            .payload = (uint8_t *)message,
            .len = strlen(message),
        };
        if (httpd_ws_send_frame_async(server, notice->fd, &frame) != ESP_OK) {
            httpd_sess_trigger_close(server, notice->fd);
        }
    }
    free(notice);
}

static void base_command_timeout_callback(TimerHandle_t timer)
{
    (void)timer;
    xSemaphoreTake(base_control_mutex, portMAX_DELAY);
    // Ignore an old expiry if a newer press has already armed a fresh limit.
    if (!base_motion_running ||
        (TickType_t)(xTaskGetTickCount() - base_motion_started_at) < pdMS_TO_TICKS(BASE_MAX_RUN_MS)) {
        xSemaphoreGive(base_control_mutex);
        return;
    }
    const esp_err_t err = servo_set_angle_percent(0);
    base_motion_running = false;
    base_motion_generation++;
    const int fd = controller_fd;
    const uint32_t generation = base_motion_generation;
    xSemaphoreGive(base_control_mutex);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to stop base at motion limit: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "Base stopped at 10-second motion limit; release and press again");
    if (fd >= 0) {
        base_limit_notice_t *notice = malloc(sizeof(*notice));
        if (notice != NULL) {
            *notice = (base_limit_notice_t){ .fd = fd, .generation = generation };
            if (httpd_queue_work(server, notify_base_limit, notice) != ESP_OK) free(notice);
        }
    }
}

static esp_err_t get_servo_handler(httpd_req_t *request)
{
    int base_angle;
    xSemaphoreTake(base_control_mutex, portMAX_DELAY);
    const esp_err_t err = servo_get_angle_percent(&base_angle);
    const int tilt_angle = tilt_angle_percent;
    xSemaphoreGive(base_control_mutex);
    if (err != ESP_OK) {
        return send_error(request, "500 Internal Server Error", "{\"error\":\"Failed to read servo state.\"}");
    }

    char response[80];
    const int response_length = snprintf(response, sizeof(response),
        "{\"base_angle_percent\":%d,\"tilt_angle_percent\":%d}", base_angle, tilt_angle);
    if (response_length < 0 || (size_t)response_length >= sizeof(response)) {
        return send_error(request, "500 Internal Server Error", "{\"error\":\"Failed to format base command.\"}");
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

static esp_err_t http_socket_open(httpd_handle_t handle, int fd)
{
    (void)handle;
    const int enabled = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0) {
        ESP_LOGE(TAG, "Could not enable TCP_NODELAY on HTTP socket");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t send_axis_angle(httpd_req_t *request, const char *axis, int angle)
{
    char response[64];
    snprintf(response, sizeof(response), "{\"axis\":\"%s\",\"angle_percent\":%d}", axis, angle);
    return send_control_message(request, response);
}

static void control_socket_close(httpd_handle_t handle, int fd)
{
    (void)handle;
    xSemaphoreTake(base_control_mutex, portMAX_DELAY);
    if (controller_fd == fd) {
        controller_fd = -1;
        controller_generation++;
        const esp_err_t err = stop_base_locked();
        if (err != ESP_OK) ESP_LOGE(TAG, "Could not stop disconnected controller: %s", esp_err_to_name(err));
    }
    xSemaphoreGive(base_control_mutex);
    close(fd);
}

static esp_err_t control_handler(httpd_req_t *request)
{
    const int fd = httpd_req_to_sockfd(request);
    if (request->method == HTTP_GET) {
        if (httpd_ws_get_fd_info(request->handle, fd) != HTTPD_WS_CLIENT_WEBSOCKET) {
            return send_error(request, "400 Bad Request", "{\"error\":\"WebSocket connection required.\"}");
        }
        xSemaphoreTake(base_control_mutex, portMAX_DELAY);
        const int previous_fd = controller_fd;
        const esp_err_t err = stop_base_locked();
        controller_fd = err == ESP_OK ? fd : -1;
        controller_generation++;
        xSemaphoreGive(base_control_mutex);
        if (previous_fd >= 0 && previous_fd != fd) {
            // A replaced page must not reconnect forever and steal control back.
            const uint8_t close_message[] = {0x03, 0xf0, 'C', 'o', 'n', 't', 'r', 'o', 'l',
                                             ' ', 't', 'a', 'k', 'e', 'n', ' ', 'o', 'v', 'e', 'r'};
            httpd_ws_frame_t close_frame = {
                .type = HTTPD_WS_TYPE_CLOSE,
                .payload = (uint8_t *)close_message,
                .len = sizeof(close_message),
            };
            httpd_ws_send_frame_async(server, previous_fd, &close_frame);
            httpd_sess_trigger_close(server, previous_fd);
        }
        if (err != ESP_OK) return ESP_FAIL;
        // The page reads both initial values from GET /api/servo after connecting.
        return ESP_OK;
    }

    httpd_ws_frame_t frame = {0};
    ESP_RETURN_ON_ERROR(httpd_ws_recv_frame(request, &frame, 0), TAG, "Could not read control frame");
    if (frame.type != HTTPD_WS_TYPE_TEXT || !frame.final ||
        frame.len == 0 || frame.len > REQUEST_BODY_MAX_LENGTH) {
        send_control_message(request, "{\"error\":\"Expected one small angle-percent command.\"}");
        return ESP_FAIL;
    }
    uint8_t body[REQUEST_BODY_MAX_LENGTH + 1];
    frame.payload = body;
    ESP_RETURN_ON_ERROR(httpd_ws_recv_frame(request, &frame, REQUEST_BODY_MAX_LENGTH),
                        TAG, "Could not read control command");
    body[frame.len] = '\0';
    // Axis-tagged commands: base:-5 or tilt:10. Bare numbers remain base commands.
    const char *axis = "base";
    const char *value = (const char *)body;
    if (strncmp(value, "base:", 5) == 0) {
        value += 5;
    } else if (strncmp(value, "tilt:", 5) == 0) {
        axis = "tilt";
        value += 5;
    }
    errno = 0;
    char *end = NULL;
    const long angle_percent = strtol(value, &end, 10);
    if (end == value || errno == ERANGE || end != (char *)body + frame.len ||
        angle_percent < -100 || angle_percent > 100) {
        return send_control_message(request, "{\"error\":\"Angle percent must be a whole number from -100 to 100.\"}");
    }

    xSemaphoreTake(base_control_mutex, portMAX_DELAY);
    if (controller_fd != fd) {
        xSemaphoreGive(base_control_mutex);
        return ESP_FAIL;
    }
    if (strcmp(axis, "tilt") == 0) {
        const esp_err_t err = servo_set_tilt_angle_percent((int)angle_percent);
        if (err == ESP_OK) tilt_angle_percent = (int)angle_percent;
        xSemaphoreGive(base_control_mutex);
        if (err != ESP_OK) {
            return send_control_message(request, "{\"error\":\"Could not apply tilt angle command.\"}");
        }
        return send_axis_angle(request, axis, (int)angle_percent);
    }
    int current_angle_percent;
    esp_err_t err = servo_get_angle_percent(&current_angle_percent);
    if (err == ESP_OK && angle_percent == 0) {
        err = stop_base_locked();
    } else if (err == ESP_OK && angle_percent != current_angle_percent) {
        err = servo_set_angle_percent((int)angle_percent);
        if (err == ESP_OK) {
            base_motion_running = true;
            base_motion_started_at = xTaskGetTickCount();
            base_motion_generation++;
            if (xTimerChangePeriod(base_command_timer, pdMS_TO_TICKS(BASE_MAX_RUN_MS),
                                   pdMS_TO_TICKS(10)) != pdPASS) {
                stop_base_locked();
                err = ESP_FAIL;
            }
        }
    }
    xSemaphoreGive(base_control_mutex);
    if (err != ESP_OK) {
        return send_control_message(request, "{\"error\":\"Could not apply base angle command.\"}");
    }
    if (angle_percent != current_angle_percent) ESP_LOGI(TAG, "Base angle command: %ld%%", angle_percent);
    return send_axis_angle(request, axis, (int)angle_percent);
}

#if CONFIG_CAM_ENABLE
// This pair belongs to the camera server for the firmware lifetime. A separate
// semaphore avoids interfering with notifications used internally by networking.
static void camera_frame_timer_callback(void *arg)
{
    (void)arg;
    xSemaphoreGive(camera_frame_ready);
}

static esp_err_t camera_pacing_init(void)
{
    if (camera_frame_timer != NULL) return ESP_OK;
    camera_frame_ready = xSemaphoreCreateBinary();
    if (camera_frame_ready == NULL) return ESP_ERR_NO_MEM;
    const esp_timer_create_args_t timer_args = {
        .callback = camera_frame_timer_callback,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "camera_frame",
    };
    const esp_err_t err = esp_timer_create(&timer_args, &camera_frame_timer);
    if (err != ESP_OK) {
        vSemaphoreDelete(camera_frame_ready);
        camera_frame_ready = NULL;
    }
    return err;
}

static esp_err_t camera_yield(void)
{
    // Capture and send at the available rate, while giving lower-priority tasks,
    // including the motor safety timer daemon, a short runnable interval.
    // A timer avoids imposing the full 10 ms RTOS tick on every frame.
    // The single camera handler starts a new alarm only after consuming the last.
    (void)xSemaphoreTake(camera_frame_ready, 0);
    const esp_err_t err = esp_timer_start_once(camera_frame_timer, CAMERA_YIELD_US);
    if (err != ESP_OK) return err;
    return xSemaphoreTake(camera_frame_ready, portMAX_DELAY) == pdTRUE ? ESP_OK : ESP_FAIL;
}

typedef struct {
    int fd;
    uint32_t generation;
    char message[192];
} camera_notice_t;

static void notify_camera(void *arg)
{
    camera_notice_t *notice = arg;
    xSemaphoreTake(base_control_mutex, portMAX_DELAY);
    const bool current = controller_fd == notice->fd &&
                         controller_generation == notice->generation;
    xSemaphoreGive(base_control_mutex);
    if (current && httpd_ws_get_fd_info(server, notice->fd) == HTTPD_WS_CLIENT_WEBSOCKET) {
        httpd_ws_frame_t frame = {
            .type = HTTPD_WS_TYPE_TEXT,
            .payload = (uint8_t *)notice->message,
            .len = strlen(notice->message),
        };
        if (httpd_ws_send_frame_async(server, notice->fd, &frame) != ESP_OK) {
            httpd_sess_trigger_close(server, notice->fd);
        }
    }
    free(notice);
}

// Called by the camera task; all WebSocket writes run on the control server task.
static void queue_camera_notice(const char *id, bool ended, double fps, unsigned age_ms, double capture_ms)
{
    camera_notice_t *notice = malloc(sizeof(*notice));
    if (notice == NULL) return;
    xSemaphoreTake(base_control_mutex, portMAX_DELAY);
    notice->fd = controller_fd;
    notice->generation = controller_generation;
    xSemaphoreGive(base_control_mutex);
    if (notice->fd < 0) {
        free(notice);
        return;
    }
    if (ended) {
        snprintf(notice->message, sizeof(notice->message),
                 "{\"camera\":\"ended\",\"id\":\"%s\"}", id);
    } else {
        snprintf(notice->message, sizeof(notice->message),
                 "{\"camera\":\"stats\",\"id\":\"%s\",\"fps\":%.1f,\"frame_age_ms\":%u,\"capture_ms\":%.1f}",
                 id, fps, age_ms, capture_ms);
    }
    if (httpd_queue_work(server, notify_camera, notice) != ESP_OK) free(notice);
}

static bool camera_stream_id(httpd_req_t *request, char id[CAMERA_STREAM_ID_MAX + 1])
{
    char query[96];
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "id", id, CAMERA_STREAM_ID_MAX + 1) != ESP_OK ||
        id[0] == '\0') return false;
    // IDs appear in JSON notices; accept only unescaped URL-safe characters.
    for (const char *p = id; *p != '\0'; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-')) return false;
    }
    return true;
}

static bool valid_camera_jpeg(const camera_fb_t *frame)
{
    return frame != NULL && frame->format == PIXFORMAT_JPEG && frame->len >= 4 &&
           frame->buf[0] == 0xff && frame->buf[1] == 0xd8 &&
           frame->buf[frame->len - 2] == 0xff && frame->buf[frame->len - 1] == 0xd9;
}

static esp_err_t camera_stream_handler(httpd_req_t *request)
{
    // The page uses port 80 and video uses port 81. Permit browser AI to read
    // video pixels when the image element opts into anonymous CORS.
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Access-Control-Allow-Origin", "*"),
                        TAG, "Failed to set camera CORS header");
    char id[CAMERA_STREAM_ID_MAX + 1];
    if (!camera_stream_id(request, id)) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Expected a URL-safe stream id (1-40 characters)");
    }
    if (!turret_camera_is_ready() && turret_camera_init() != ESP_OK) {
        const esp_err_t err = httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                                "Camera initialization failed");
        queue_camera_notice(id, true, 0, 0, 0);
        return err;
    }

    esp_err_t err = httpd_resp_set_type(request,
        "multipart/x-mixed-replace;boundary=" CAMERA_STREAM_BOUNDARY);
    if (err == ESP_OK) err = httpd_resp_set_hdr(request, "Cache-Control", "no-store, no-transform");
    if (err == ESP_OK) err = httpd_resp_set_hdr(request, "X-Accel-Buffering", "no");
    if (err != ESP_OK) {
        queue_camera_notice(id, true, 0, 0, 0);
        return err;
    }

    int64_t stats_started = esp_timer_get_time();
    int64_t log_started = stats_started;
    unsigned stats_frames = 0;
    unsigned log_frames = 0;
    uint64_t log_bytes = 0;
    int64_t stats_capture_us = 0;
    int64_t log_capture_us = 0;
    int64_t log_send_us = 0;
    int64_t log_age_us = 0;
    bool stream_started = false;
    while (true) {
        const int64_t cycle_started = esp_timer_get_time();
        camera_fb_t *frame = turret_camera_acquire_frame();
        const int64_t capture_us = esp_timer_get_time() - cycle_started;
        if (!valid_camera_jpeg(frame)) {
            if (frame != NULL) turret_camera_return_frame(frame);
            turret_camera_reset();
            ESP_LOGW(TAG, "Camera stream capture failed; reconnect will initialize the camera again");
            if (!stream_started) {
                httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera capture failed");
            }
            err = ESP_FAIL;
            break;
        }

        // One multipart header chunk avoids separate boundary/header writes.
        char header[128];
        const int header_length = snprintf(header, sizeof(header),
            "\r\n--" CAMERA_STREAM_BOUNDARY "\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
            (unsigned)frame->len);
        if (header_length < 0 || (size_t)header_length >= sizeof(header)) {
            turret_camera_return_frame(frame);
            err = ESP_FAIL;
            break;
        }
        const int64_t send_started = esp_timer_get_time();
        err = httpd_resp_send_chunk(request, header, header_length);
        if (err == ESP_OK) stream_started = true;
        if (err == ESP_OK) err = httpd_resp_send_chunk(request, (const char *)frame->buf, frame->len);
        const int64_t sent_at = esp_timer_get_time();
        const int64_t captured_at = (int64_t)frame->timestamp.tv_sec * 1000000 + frame->timestamp.tv_usec;
        const int64_t age_us = sent_at > captured_at ? sent_at - captured_at : 0;
        const size_t bytes = frame->len;
        turret_camera_return_frame(frame);
        if (err != ESP_OK) break;

        stats_frames++;
        log_frames++;
        log_bytes += bytes;
        stats_capture_us += capture_us;
        log_capture_us += capture_us;
        log_send_us += sent_at - send_started;
        log_age_us += age_us;
        if (sent_at - stats_started >= 2000000) {
            queue_camera_notice(id, false, stats_frames * 1000000.0 / (sent_at - stats_started),
                                (unsigned)(age_us / 1000), stats_capture_us / (1000.0 * stats_frames));
            stats_started = sent_at;
            stats_frames = 0;
            stats_capture_us = 0;
        }
        if (sent_at - log_started >= 5000000) {
            ESP_LOGI(TAG, "Camera TX %.1f fps; average JPEG %u bytes, capture %.1f ms, send %.1f ms, frame age %.1f ms",
                     log_frames * 1000000.0 / (sent_at - log_started),
                     (unsigned)(log_bytes / log_frames), log_capture_us / (1000.0 * log_frames),
                     log_send_us / (1000.0 * log_frames),
                     log_age_us / (1000.0 * log_frames));
            log_started = sent_at;
            log_frames = 0;
            log_bytes = 0;
            log_capture_us = 0;
            log_send_us = 0;
            log_age_us = 0;
        }

        err = camera_yield();
        if (err != ESP_OK) break;
    }
    ESP_LOGI(TAG, "Camera stream ended: %s", esp_err_to_name(err));
    queue_camera_notice(id, true, 0, 0, 0);
    return err;
}

static esp_err_t camera_snapshot_handler(httpd_req_t *request)
{
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Access-Control-Allow-Origin", "*"),
                        TAG, "Failed to set camera CORS header");
    if (!turret_camera_is_ready()) {
        if (turret_camera_init() != ESP_OK) {
            return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera initialization failed");
        }
    }
    camera_fb_t *frame = turret_camera_acquire_frame();
    if (frame == NULL) {
        ESP_LOGW(TAG, "Camera capture failed; next snapshot will retry initialization");
        turret_camera_reset();
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Camera capture failed");
    }
    if (!valid_camera_jpeg(frame)) {
        turret_camera_return_frame(frame);
        turret_camera_reset();
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Invalid camera JPEG");
    }
    esp_err_t err = httpd_resp_set_type(request, "image/jpeg");
    if (err == ESP_OK) err = httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (err == ESP_OK) err = httpd_resp_send(request, (const char *)frame->buf, frame->len);
    turret_camera_return_frame(frame);
    return err;
}
#endif

esp_err_t web_ui_start(void)
{
    const size_t ssid_length = strlen(CONFIG_WEB_UI_AP_SSID);
    const size_t password_length = strlen(CONFIG_WEB_UI_AP_PASSWORD);
    const size_t station_ssid_length = strlen(CONFIG_WEB_UI_STA_SSID);
    const size_t station_password_length = strlen(CONFIG_WEB_UI_STA_PASSWORD);
    const bool station_enabled = station_ssid_length > 0;

    if (ssid_length == 0 || ssid_length > 32 || password_length < 8 || password_length > 63) {
        ESP_LOGE(TAG, "SoftAP SSID must be 1-32 characters and password 8-63 characters");
        return ESP_ERR_INVALID_ARG;
    }
    if (station_ssid_length > 32 ||
        (station_enabled && station_password_length > 0 &&
         (station_password_length < 8 || station_password_length > 63))) {
        ESP_LOGE(TAG, "Local Wi-Fi SSID must be at most 32 characters and password empty or 8-63 characters");
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Network interface initialization failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Default event loop creation failed");
    if (esp_netif_create_default_wifi_ap() == NULL) {
        return ESP_FAIL;
    }
    if (station_enabled && esp_netif_create_default_wifi_sta() == NULL) {
        return ESP_FAIL;
    }

    const wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_config), TAG, "Wi-Fi driver initialization failed");
    const wifi_mode_t wifi_mode = station_enabled ? WIFI_MODE_APSTA : WIFI_MODE_AP;
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(wifi_mode), TAG, "Wi-Fi mode configuration failed");

    wifi_config_t ap_config = {0};
    memcpy(ap_config.ap.ssid, CONFIG_WEB_UI_AP_SSID, ssid_length);
    memcpy(ap_config.ap.password, CONFIG_WEB_UI_AP_PASSWORD, password_length);
    ap_config.ap.ssid_len = (uint8_t)ssid_length;
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config), TAG, "SoftAP credentials configuration failed");

    if (station_enabled) {
        wifi_config_t station_config = {0};
        memcpy(station_config.sta.ssid, CONFIG_WEB_UI_STA_SSID, station_ssid_length);
        memcpy(station_config.sta.password, CONFIG_WEB_UI_STA_PASSWORD, station_password_length);
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &station_config),
                            TAG, "Local Wi-Fi credentials configuration failed");
        ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL),
                            TAG, "Wi-Fi event handler registration failed");
        ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL),
                            TAG, "IP event handler registration failed");
        ESP_LOGI(TAG, "Connecting to local Wi-Fi network '%s'", CONFIG_WEB_UI_STA_SSID);
    }

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "SoftAP start failed");

    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "Could not disable Wi-Fi power saving");

    base_control_mutex = xSemaphoreCreateMutex();
    if (base_control_mutex == NULL) return ESP_ERR_NO_MEM;
    base_command_timer = xTimerCreate("base_limit",
                                      pdMS_TO_TICKS(BASE_MAX_RUN_MS),
                                      pdFALSE,
                                      NULL,
                                      base_command_timeout_callback);
    if (base_command_timer == NULL) {
        ESP_LOGE(TAG, "Failed to create base command timeout timer");
        return ESP_ERR_NO_MEM;
    }

    httpd_config_t server_config = HTTPD_DEFAULT_CONFIG();
    // HTML, CSS, five scripts, base status, and the control WebSocket.
    server_config.max_uri_handlers = 9;
    // Both HTTP servers share LWIP_MAX_SOCKETS; leave room for their internal sockets.
    server_config.max_open_sockets = 3;
    server_config.lru_purge_enable = false;
    server_config.open_fn = http_socket_open;
    server_config.close_fn = control_socket_close;
    server_config.keep_alive_enable = true;
    server_config.keep_alive_idle = 2;
    server_config.keep_alive_interval = 1;
    server_config.keep_alive_count = 3;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &server_config), TAG, "HTTP server start failed");

    const httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_handler,
    };
    const httpd_uri_t get_servo_uri = {
        .uri = "/api/servo",
        .method = HTTP_GET,
        .handler = get_servo_handler,
    };
    const httpd_uri_t styles_uri = {
        .uri = "/styles.css",
        .method = HTTP_GET,
        .handler = styles_handler,
    };
    const httpd_uri_t script_uri = {
        .uri = "/app.js",
        .method = HTTP_GET,
        .handler = script_handler,
    };
    const httpd_uri_t control_uri = {
        .uri = "/control",
        .method = HTTP_GET,
        .handler = control_handler,
        .is_websocket = true,
    };
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &index_uri), TAG, "Control page route registration failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &styles_uri), TAG, "Styles route registration failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &script_uri), TAG, "Script route registration failed");
    const char *module_paths[] = { "/servo.js", "/cam.js", "/log.js", "/connection.js" };
    for (size_t i = 0; i < sizeof(module_paths) / sizeof(module_paths[0]); i++) {
        const httpd_uri_t module_uri = {
            .uri = module_paths[i],
            .method = HTTP_GET,
            .handler = script_handler,
        };
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &module_uri), TAG, "Module route registration failed");
    }
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &get_servo_uri), TAG, "Servo read route registration failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &control_uri), TAG, "Base control route registration failed");
    ESP_LOGI(TAG, "HTTP control server started on port %d", server_config.server_port);

#if CONFIG_CAM_ENABLE
    httpd_config_t camera_config = HTTPD_DEFAULT_CONFIG();
    camera_config.server_port = CAMERA_HTTP_PORT;
    camera_config.ctrl_port = server_config.ctrl_port + 1;
    camera_config.max_open_sockets = 1;
    camera_config.lru_purge_enable = true;
    camera_config.task_priority = tskIDLE_PRIORITY + 3;
    camera_config.open_fn = http_socket_open;
    esp_err_t camera_err = camera_pacing_init();
    if (camera_err == ESP_OK) camera_err = httpd_start(&camera_server, &camera_config);
    if (camera_err == ESP_OK) {
        const httpd_uri_t camera_stream_uri = {
            .uri = "/stream",
            .method = HTTP_GET,
            .handler = camera_stream_handler,
        };
        const httpd_uri_t camera_snapshot_uri = {
            .uri = "/snapshot",
            .method = HTTP_GET,
            .handler = camera_snapshot_handler,
        };
        camera_err = httpd_register_uri_handler(camera_server, &camera_stream_uri);
        if (camera_err == ESP_OK) {
            camera_err = httpd_register_uri_handler(camera_server, &camera_snapshot_uri);
        }
        if (camera_err != ESP_OK) {
            ESP_LOGW(TAG, "Camera route registration failed: %s",
                     esp_err_to_name(camera_err));
            httpd_stop(camera_server);
            camera_server = NULL;
        }
    } else {
        ESP_LOGW(TAG, "Camera server start failed: %s", esp_err_to_name(camera_err));
    }
    if (camera_err == ESP_OK) {
        ESP_LOGI(TAG, "Camera stream runs without a fixed FPS cap on HTTP port %d", CAMERA_HTTP_PORT);
    }
#endif

    ESP_LOGI(TAG, "Control Wi-Fi network '%s' started; fallback address is http://192.168.4.1",
             CONFIG_WEB_UI_AP_SSID);
    return ESP_OK;
}
