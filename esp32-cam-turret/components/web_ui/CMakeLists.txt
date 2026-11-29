idf_component_register(SRCS "web_ui.c" "web_servo.c" "web_camera.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES cam esp_event esp_http_server esp_netif esp_wifi esp_timer servo
                       EMBED_FILES "index.html.gz" "styles.css.gz" "app.js.gz"
                                   "servo.js.gz" "cam.js.gz" "log.js.gz" "connection.js.gz")
