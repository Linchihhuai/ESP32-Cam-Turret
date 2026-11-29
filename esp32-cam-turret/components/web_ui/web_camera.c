// Camera capture, MJPEG/snapshot responses, and stream status formatting.
#include "web_ui_internal.h"

#if CONFIG_CAM_ENABLE
#include <stdio.h>
#include <string.h>
#include "cam.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define CAMERA_YIELD_US 1000
#define CAMERA_STATS_INTERVAL_US 2000000
#define CAMERA_LOG_INTERVAL_US 5000000
#define CAMERA_STREAM_ID_MAX 40
#define CAMERA_STREAM_BOUNDARY "turret-camera-frame"
static const char *TAG = "turret_web";
static SemaphoreHandle_t camera_pacing_done;
static esp_timer_handle_t camera_pacing_timer;

// The ESP timer task signals that the brief pacing delay has elapsed.
// This semaphore does NOT indicate that an image is ready.
static void camera_pacing_timer_callback(void *arg)
{
    (void)arg;
    xSemaphoreGive(camera_pacing_done);
}

esp_err_t camera_pacing_init(void)
{
    if (camera_pacing_timer != NULL)
    {
        return ESP_OK;
    }
    camera_pacing_done = xSemaphoreCreateBinary();
    if (camera_pacing_done == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t timer_args = {
        .callback = camera_pacing_timer_callback,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "camera_frame",
    };
    const esp_err_t err = esp_timer_create(&timer_args, &camera_pacing_timer);
    if (err != ESP_OK)
    {
        vSemaphoreDelete(camera_pacing_done);
        camera_pacing_done = NULL;
    }
    return err;
}

static esp_err_t camera_yield(void)
{
    // Capture and send at the available rate, while giving lower-priority tasks,
    // including the motor safety timer daemon, a short runnable interval.
    // A timer avoids imposing the full 10 ms RTOS tick on every frame.
    // The single camera handler starts a new alarm only after consuming the last.
    (void)xSemaphoreTake(camera_pacing_done, 0);
    const esp_err_t err = esp_timer_start_once(camera_pacing_timer, CAMERA_YIELD_US);
    if (err != ESP_OK)
    {
        return err;
    }
    return xSemaphoreTake(camera_pacing_done, portMAX_DELAY) == pdTRUE ? ESP_OK : ESP_FAIL;
}

// Called by the camera task; WebSocket delivery belongs to the control module.
static void queue_camera_notice(const char *id, bool ended, double fps, unsigned age_ms)
{
    char message[192];
    if (ended)
    {
        snprintf(message, sizeof(message), "{\"camera\":\"ended\",\"id\":\"%s\"}", id);
    }
    else
    {
        snprintf(message, sizeof(message),
                 "{\"camera\":\"stats\",\"id\":\"%s\",\"fps\":%.1f,\"frame_age_ms\":%u}", id, fps,
                 age_ms);
    }
    web_control_queue_notice(message);
}

static bool camera_stream_id(httpd_req_t *request, char id[CAMERA_STREAM_ID_MAX + 1])
{
    char query[96];
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "id", id, CAMERA_STREAM_ID_MAX + 1) != ESP_OK || id[0] == '\0')
    {
        return false;
    }
    // IDs appear in JSON notices; accept only unescaped URL-safe characters.
    for (const char *p = id; *p != '\0'; p++)
    {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
              *p == '_' || *p == '-'))
        {
            return false;
        }
    }
    return true;
}

static bool valid_camera_jpeg(const camera_fb_t *frame)
{
    return frame != NULL && frame->format == PIXFORMAT_JPEG && frame->len >= 4 &&
           frame->buf[0] == 0xff && frame->buf[1] == 0xd8 && frame->buf[frame->len - 2] == 0xff &&
           frame->buf[frame->len - 1] == 0xd9;
}

// Per-stream counters keep performance reporting out of the capture/send loop.
typedef struct
{
    int64_t stats_started;
    int64_t log_started;
    unsigned stats_frames;
    unsigned log_frames;
    uint64_t log_bytes;
    int64_t log_capture_us;
    int64_t log_send_us;
    int64_t log_age_us;
} camera_stats_t;

static void record_camera_frame(camera_stats_t *stats, const char *id, size_t bytes,
                                int64_t capture_us, int64_t send_us, int64_t age_us,
                                int64_t sent_at)
{
    stats->stats_frames++;
    stats->log_frames++;
    stats->log_bytes += bytes;
    stats->log_capture_us += capture_us;
    stats->log_send_us += send_us;
    stats->log_age_us += age_us;
    if (sent_at - stats->stats_started >= CAMERA_STATS_INTERVAL_US)
    {
        queue_camera_notice(id, false,
                            stats->stats_frames * 1000000.0 / (sent_at - stats->stats_started),
                            (unsigned)(age_us / 1000));
        stats->stats_started = sent_at;
        stats->stats_frames = 0;
    }
    if (sent_at - stats->log_started >= CAMERA_LOG_INTERVAL_US)
    {
        ESP_LOGI(TAG,
                 "Camera TX %.1f fps; average JPEG %u bytes, capture %.1f ms, send %.1f ms, frame "
                 "age %.1f ms",
                 stats->log_frames * 1000000.0 / (sent_at - stats->log_started),
                 (unsigned)(stats->log_bytes / stats->log_frames),
                 stats->log_capture_us / (1000.0 * stats->log_frames),
                 stats->log_send_us / (1000.0 * stats->log_frames),
                 stats->log_age_us / (1000.0 * stats->log_frames));
        stats->log_started = sent_at;
        stats->log_frames = 0;
        stats->log_bytes = 0;
        stats->log_capture_us = 0;
        stats->log_send_us = 0;
        stats->log_age_us = 0;
    }
}

// Called by the camera HTTP server task when Start feed requests /stream.
esp_err_t camera_stream_handler(httpd_req_t *request)
{
    // The page (port 80) and video (port 81) have different browser origins.
    // CORS lets the page read image pixels when it requests anonymous access.
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Access-Control-Allow-Origin", "*"), TAG,
                        "Failed to set camera CORS header");
    char id[CAMERA_STREAM_ID_MAX + 1];
    if (!camera_stream_id(request, id))
    {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Expected a URL-safe stream id (1-40 characters)");
    }
    if (!turret_camera_is_ready() && turret_camera_init() != ESP_OK)
    {
        const esp_err_t err = httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                                  "Camera initialization failed");
        queue_camera_notice(id, true, 0, 0);
        return err;
    }

    esp_err_t err =
        httpd_resp_set_type(request, "multipart/x-mixed-replace;boundary=" CAMERA_STREAM_BOUNDARY);
    if (err == ESP_OK)
    {
        err = httpd_resp_set_hdr(request, "Cache-Control", "no-store, no-transform");
    }
    if (err == ESP_OK)
    {
        err = httpd_resp_set_hdr(request, "X-Accel-Buffering", "no");
    }
    if (err != ESP_OK)
    {
        queue_camera_notice(id, true, 0, 0);
        return err;
    }

    const int64_t started_at = esp_timer_get_time();
    camera_stats_t stats = {.stats_started = started_at, .log_started = started_at};
    bool stream_started = false;
    while (true)
    {
        const int64_t cycle_started = esp_timer_get_time();
        // Borrow a driver-owned buffer; return it on every exit path.
        camera_fb_t *frame = turret_camera_acquire_frame();
        const int64_t capture_us = esp_timer_get_time() - cycle_started;
        if (!valid_camera_jpeg(frame))
        {
            if (frame != NULL)
            {
                turret_camera_return_frame(frame);
            }
            turret_camera_reset();
            ESP_LOGW(TAG,
                     "Camera stream capture failed; reconnect will initialize the camera again");
            if (!stream_started)
            {
                httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                    "Camera capture failed");
            }
            err = ESP_FAIL;
            break;
        }

        // One multipart header chunk avoids separate boundary/header writes.
        char header[128];
        const int header_length =
            snprintf(header, sizeof(header),
                     "\r\n--" CAMERA_STREAM_BOUNDARY
                     "\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                     (unsigned)frame->len);
        if (header_length < 0 || (size_t)header_length >= sizeof(header))
        {
            turret_camera_return_frame(frame);
            err = ESP_FAIL;
            break;
        }
        const int64_t send_started = esp_timer_get_time();
        err = httpd_resp_send_chunk(request, header, header_length);
        if (err == ESP_OK)
        {
            stream_started = true;
        }
        if (err == ESP_OK)
        {
            err = httpd_resp_send_chunk(request, (const char *)frame->buf, frame->len);
        }
        const int64_t sent_at = esp_timer_get_time();
        const int64_t captured_at =
            (int64_t)frame->timestamp.tv_sec * 1000000 + frame->timestamp.tv_usec;
        const int64_t age_us = sent_at > captured_at ? sent_at - captured_at : 0;
        // Save needed metadata before returning the buffer; do not read it afterward.
        const size_t bytes = frame->len;
        turret_camera_return_frame(frame);
        if (err != ESP_OK)
        {
            break;
        }

        record_camera_frame(&stats, id, bytes, capture_us, sent_at - send_started, age_us, sent_at);

        err = camera_yield();
        if (err != ESP_OK)
        {
            break;
        }
    }
    ESP_LOGI(TAG, "Camera stream ended: %s", esp_err_to_name(err));
    queue_camera_notice(id, true, 0, 0);
    return err;
}

// Called by the camera HTTP server task for a single /snapshot JPEG.
esp_err_t camera_snapshot_handler(httpd_req_t *request)
{
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Access-Control-Allow-Origin", "*"), TAG,
                        "Failed to set camera CORS header");
    if (!turret_camera_is_ready())
    {
        if (turret_camera_init() != ESP_OK)
        {
            return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                       "Camera initialization failed");
        }
    }
    camera_fb_t *frame = turret_camera_acquire_frame();
    if (frame == NULL)
    {
        ESP_LOGW(TAG, "Camera capture failed; next snapshot will retry initialization");
        turret_camera_reset();
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Camera capture failed");
    }
    if (!valid_camera_jpeg(frame))
    {
        turret_camera_return_frame(frame);
        turret_camera_reset();
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Invalid camera JPEG");
    }
    esp_err_t err = httpd_resp_set_type(request, "image/jpeg");
    if (err == ESP_OK)
    {
        err = httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    }
    if (err == ESP_OK)
    {
        err = httpd_resp_send(request, (const char *)frame->buf, frame->len);
    }
    turret_camera_return_frame(frame);
    return err;
}
#endif
