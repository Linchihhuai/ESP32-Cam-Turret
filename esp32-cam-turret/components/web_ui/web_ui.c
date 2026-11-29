// Wi-Fi, HTTP server setup, embedded assets, and URL route registration.
#include "web_ui.h"
#include "web_ui_internal.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "lwip/sockets.h"

#if CONFIG_CAM_ENABLE
#define CAMERA_HTTP_PORT 81
#endif

static const char *TAG = "turret_web";
static httpd_handle_t server;
#if CONFIG_CAM_ENABLE
static httpd_handle_t camera_server;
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

// Called by the ESP-IDF event task when station Wi-Fi changes state.
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id,
                               void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        const esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to start connecting to local Wi-Fi: %s", esp_err_to_name(err));
        }
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        const wifi_event_sta_disconnected_t *event =
            (const wifi_event_sta_disconnected_t *)event_data;
        ESP_LOGW(TAG, "Disconnected from local Wi-Fi (reason %d); retrying", event->reason);
        const esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to retry local Wi-Fi connection: %s", esp_err_to_name(err));
        }
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Connected to local Wi-Fi; open http://" IPSTR, IP2STR(&event->ip_info.ip));
    }
}

// Short HTTP requests must not occupy the slots needed by the control socket.
esp_err_t finish_http_response(httpd_req_t *request, esp_err_t result)
{
    if (result != ESP_OK)
    {
        return result;
    }
    return httpd_sess_trigger_close(request->handle, httpd_req_to_sockfd(request));
}

static esp_err_t send_asset(httpd_req_t *request, const uint8_t *start, const uint8_t *end,
                            const char *content_type)
{
    ESP_RETURN_ON_ERROR(httpd_resp_set_type(request, content_type), TAG,
                        "Failed to set control page content type");
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Content-Encoding", "gzip"), TAG,
                        "Failed to set control page compression header");
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Cache-Control", "no-store"), TAG,
                        "Failed to set control page cache header");
    ESP_RETURN_ON_ERROR(httpd_resp_set_hdr(request, "Connection", "close"), TAG,
                        "Failed to set page connection header");
    return finish_http_response(
        request, httpd_resp_send(request, (const char *)start, (size_t)(end - start)));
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
    const struct
    {
        const char *uri;
        const uint8_t *start;
        const uint8_t *end;
    } scripts[] = {
        {"/app.js", app_js_gz_start, app_js_gz_end},
        {"/servo.js", servo_js_gz_start, servo_js_gz_end},
        {"/cam.js", cam_js_gz_start, cam_js_gz_end},
        {"/log.js", log_js_gz_start, log_js_gz_end},
        {"/connection.js", connection_js_gz_start, connection_js_gz_end},
    };
    const size_t path_length = strcspn(request->uri, "?");
    for (size_t i = 0; i < sizeof(scripts) / sizeof(scripts[0]); i++)
    {
        if (strlen(scripts[i].uri) == path_length &&
            strncmp(request->uri, scripts[i].uri, path_length) == 0)
        {
            return send_asset(request, scripts[i].start, scripts[i].end,
                              "application/javascript; charset=utf-8");
        }
    }
    return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "Script not found");
}

esp_err_t send_error(httpd_req_t *request, const char *status, const char *message)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Connection", "close");
    return finish_http_response(request, httpd_resp_sendstr(request, message));
}

static esp_err_t http_socket_open(httpd_handle_t handle, int fd)
{
    (void)handle;
    const int enabled = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0)
    {
        ESP_LOGE(TAG, "Could not enable TCP_NODELAY on HTTP socket");
        return ESP_FAIL;
    }
    return ESP_OK;
}

// AP provides a direct connection; STA optionally joins the user's router.
static esp_err_t start_wifi(void)
{
    const size_t ssid_length = strlen(CONFIG_WEB_UI_AP_SSID);
    const size_t password_length = strlen(CONFIG_WEB_UI_AP_PASSWORD);
    const size_t station_ssid_length = strlen(CONFIG_WEB_UI_STA_SSID);
    const size_t station_password_length = strlen(CONFIG_WEB_UI_STA_PASSWORD);
    const bool station_enabled = station_ssid_length > 0;

    if (ssid_length == 0 || ssid_length > 32 || password_length < 8 || password_length > 63)
    {
        ESP_LOGE(TAG, "SoftAP SSID must be 1-32 characters and password 8-63 characters");
        return ESP_ERR_INVALID_ARG;
    }
    if (station_ssid_length > 32 || (station_enabled && station_password_length > 0 &&
                                     (station_password_length < 8 || station_password_length > 63)))
    {
        ESP_LOGE(
            TAG,
            "Local Wi-Fi SSID must be at most 32 characters and password empty or 8-63 characters");
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Network interface initialization failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Default event loop creation failed");
    if (esp_netif_create_default_wifi_ap() == NULL)
    {
        return ESP_FAIL;
    }
    if (station_enabled && esp_netif_create_default_wifi_sta() == NULL)
    {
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

    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config), TAG,
                        "SoftAP credentials configuration failed");

    if (station_enabled)
    {
        wifi_config_t station_config = {0};
        memcpy(station_config.sta.ssid, CONFIG_WEB_UI_STA_SSID, station_ssid_length);
        memcpy(station_config.sta.password, CONFIG_WEB_UI_STA_PASSWORD, station_password_length);
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &station_config), TAG,
                            "Local Wi-Fi credentials configuration failed");
        ESP_RETURN_ON_ERROR(
            esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL), TAG,
            "Wi-Fi event handler registration failed");
        ESP_RETURN_ON_ERROR(
            esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL),
            TAG, "IP event handler registration failed");
        ESP_LOGI(TAG, "Connecting to local Wi-Fi network '%s'", CONFIG_WEB_UI_STA_SSID);
    }

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "SoftAP start failed");

    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "Could not disable Wi-Fi power saving");

    return ESP_OK;
}

// Called once at startup. Handlers run later when browser requests arrive.
static esp_err_t start_control_server(uint16_t *control_port)
{
    httpd_config_t server_config = HTTPD_DEFAULT_CONFIG();
    // HTML, CSS, five scripts, servo status, and the control WebSocket.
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
    web_servo_bind_server(server);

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
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &index_uri), TAG,
                        "Control page route registration failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &styles_uri), TAG,
                        "Styles route registration failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &script_uri), TAG,
                        "Script route registration failed");
    const char *module_paths[] = {"/servo.js", "/cam.js", "/log.js", "/connection.js"};
    for (size_t i = 0; i < sizeof(module_paths) / sizeof(module_paths[0]); i++)
    {
        const httpd_uri_t module_uri = {
            .uri = module_paths[i],
            .method = HTTP_GET,
            .handler = script_handler,
        };
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &module_uri), TAG,
                            "Module route registration failed");
    }
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &get_servo_uri), TAG,
                        "Servo read route registration failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &control_uri), TAG,
                        "Base control route registration failed");
    ESP_LOGI(TAG, "HTTP control server started on port %d", server_config.server_port);
    *control_port = server_config.ctrl_port;
    return ESP_OK;
}

#if CONFIG_CAM_ENABLE
// Camera startup failure is logged but must not disable servo control.
static void start_camera_server(uint16_t control_port)
{
    httpd_config_t camera_config = HTTPD_DEFAULT_CONFIG();
    camera_config.server_port = CAMERA_HTTP_PORT;
    // ctrl_port is the server's internal UDP port, not the browser-facing HTTP port.
    camera_config.ctrl_port = control_port + 1;
    camera_config.max_open_sockets = 1;
    camera_config.lru_purge_enable = true;
    camera_config.task_priority = tskIDLE_PRIORITY + 3;
    camera_config.open_fn = http_socket_open;
    esp_err_t camera_err = camera_pacing_init();
    if (camera_err == ESP_OK)
    {
        camera_err = httpd_start(&camera_server, &camera_config);
    }
    if (camera_err == ESP_OK)
    {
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
        if (camera_err == ESP_OK)
        {
            camera_err = httpd_register_uri_handler(camera_server, &camera_snapshot_uri);
        }
        if (camera_err != ESP_OK)
        {
            ESP_LOGW(TAG, "Camera route registration failed: %s", esp_err_to_name(camera_err));
            httpd_stop(camera_server);
            camera_server = NULL;
        }
    }
    else
    {
        ESP_LOGW(TAG, "Camera server start failed: %s", esp_err_to_name(camera_err));
    }
    if (camera_err == ESP_OK)
    {
        ESP_LOGI(TAG, "Camera stream runs without a fixed FPS cap on HTTP port %d",
                 CAMERA_HTTP_PORT);
    }
}
#endif

esp_err_t web_ui_start(void)
{
    // ESP_RETURN_ON_ERROR logs a failed operation and returns immediately.
    ESP_RETURN_ON_ERROR(start_wifi(), TAG, "Wi-Fi initialization failed");
    ESP_RETURN_ON_ERROR(web_servo_init(), TAG, "Servo control initialization failed");

    uint16_t control_port;
    ESP_RETURN_ON_ERROR(start_control_server(&control_port), TAG,
                        "Control server initialization failed");
#if CONFIG_CAM_ENABLE
    start_camera_server(control_port);
#endif
    ESP_LOGI(TAG, "Control Wi-Fi network '%s' started; fallback address is http://192.168.4.1",
             CONFIG_WEB_UI_AP_SSID);
    return ESP_OK;
}
