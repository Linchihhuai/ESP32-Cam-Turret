# ESP32-CAM Turret

ESP-IDF firmware for an ESP32-CAM turret. The current firmware hosts a Wi-Fi control page and uses its single servo output for base rotation; tilt control is disabled.

## Components

- `app`: initializes NVS and the base servo, then starts the web control. Camera support is optional and disabled by default.
- `servo`: generates 50 Hz servo PWM with the LEDC peripheral and tracks the commanded angle percentage.
- `web_ui`: serves the control page and base API over the ESP32 SoftAP and, when configured, the local Wi-Fi network.
- `cam`: initializes the OV5640 and provides JPEG frames for the camera preview.

## Servo test wiring

- Servo signal: GPIO 14 by default. Change **Turret application > Servo signal GPIO** in `idf.py menuconfig` if needed.
- Servo power: use a regulated supply appropriate for the servo, not the ESP32-CAM 3.3 V output.
- Connect the servo supply ground and ESP32-CAM ground together.
- GPIO 14 is also used by the microSD interface on common ESP32-CAM boards; leave microSD unused or select another exposed output-capable GPIO.

The base output is configured for a continuous-rotation servo: the `angle_percent` command ranges from -100% to +100%, with 0% mapped to a nominal neutral pulse of 1500 microseconds. This name is an API command label; on this continuous-rotation servo the existing pulse mapping still controls rotation direction and speed, not a target position. The web controls use -5% left and +10% right drive commands and send neutral when released. Neutral pulse widths vary between servos; if the base creeps while stopped, calibrate the neutral value for the specific servo before use.

## Base control

1. Connect the base servo signal wire to the configured GPIO (GPIO 14 by default), and power the servo from a suitable regulated supply. Connect the servo and ESP32 grounds together.
2. In `idf.py menuconfig`, set **Turret web control > Local Wi-Fi network name** and **Local Wi-Fi password** to your 2.4 GHz network credentials. Leave the SSID empty to use only the ESP32 control network. Credentials belong in the local `sdkconfig`; do not commit them. You can also change **Control Wi-Fi password** from its test default.
3. Build, flash, and open the serial monitor with `idf.py -p COMx flash monitor`.
4. After boot, watch the serial monitor for `Connected to local Wi-Fi; open http://...` and browse to that address from a device on the same network. The ESP32-S3 supports 2.4 GHz Wi-Fi; a 5 GHz-only network will not work.
5. The `Turret-Control` Wi-Fi network remains available as a fallback at `http://192.168.4.1`. Connect directly to it using the configured control password if the ESP32 cannot join the local network.
6. Hold left or right to rotate the base; release to stop. The initial drive commands are -5% left and +10% right to account for possible neutral asymmetry in the continuous-rotation servo. These angle-percent commands do not specify a target position; how far the base turns depends on how long the button is held. Adjust the two values in `components/web_ui/index.html` to calibrate your servo. Commands use one ordered WebSocket connection: one angle-percent command on press and one neutral command on release, with no heartbeat requests. Closing the controlling connection stops the servo. Each press is limited to 10 seconds; release and press again to continue. This fixed limit also bounds motion if a stop command is lost before a disconnection is detected. The up/down tilt buttons remain visible but disabled because no tilt servo is connected.

## Camera preview (optional)

Camera support is disabled by default. To enable it, select **Turret camera > Enable OV5640 camera preview** in `idf.py menuconfig`. Camera initialization is deferred until the first image request. The webpage starts the feed only when you click **Start feed**. A dedicated HTTP server on port 81 sends native MJPEG at `/stream`, sending QVGA 320x240 frames as fast as capture and Wi-Fi permit, without a fixed FPS cap. The browser renders it directly in an image element; there is no JavaScript multipart parser or per-frame snapshot polling. The control page and ordered WebSocket remain on port 80, and the camera HTTP task has lower priority than the control HTTP task. Hidden pages pause the feed and visible pages resume it after the control connection is ready. The camera pin defaults in **Turret camera** match this board pin map: XCLK 15, PCLK 13, VSYNC 6, HREF 7, D0-D7 11/9/8/10/12/18/17/16, SIOD 4, SIOC 5, with PWDN and RESET unused. Change them if your board wiring differs.

The capture settings use 20 MHz XCLK, QVGA 320x240, two PSRAM frame buffers, and `CAMERA_GRAB_LATEST`. JPEG quality is configured in `components/cam/cam.c`; startup logs report the actual configured value. Direct PSRAM DMA is disabled: the esp32-camera 2.1.8 DMA path can reject OV5640 JPEGs with `NO-EOI`, eventually causing capture timeouts. Frame buffers still reside in PSRAM; capture uses the driver's normal DMA/copy path, which checks the whole JPEG for its end marker. Keep **Camera configuration > Enable PSRAM DMA mode by default** disabled in existing configurations as well. See the [matching upstream OV5640 report](https://github.com/espressif/esp32-camera/issues/858). Capture continues while a frame is transmitted, and older queued frames are replaced rather than building a delayed backlog. Each frame cycle blocks for only 1 ms through a one-shot timer to leave CPU time for control and safety tasks; capture and transmission otherwise determine the actual FPS. There is no 30 FPS pacing limit and no queue of old frames to catch up on. The JPEG `/snapshot` endpoint remains available for diagnostics when the stream is stopped.

The CPU runs at 240 MHz with compiler performance optimization enabled. Lower JPEG quality numbers retain more detail at the cost of larger images, while QVGA reduces the number of pixels to copy and transmit. Shrinking the CSS preview changes only its display size, not the transmitted JPEG resolution or network load. Automatic exposure, gain, and white balance retain the driver defaults so people and gestures remain visible as lighting changes. No recognition model or human/pose/gesture detection is installed by this change: it prepares the camera feed for a separately selected model. Small hands, fingers, and distant body parts still need close framing, sharp focus, and adequate lighting at this resolution; recognition accuracy must be tested with the actual model.

The page displays measured stream FPS and frame age at ESP32 send completion, reported over the existing control WebSocket. This counts successfully sent frames, not verified browser display frames. The firmware also logs average JPEG size, capture wait, send time, and frame age periodically. Frame age at ESP32 send completion does not include subsequent delivery, browser decoding, or display latency. The actual maximum FPS requires measurement after flashing: sensor timing, exposure, Wi-Fi throughput, and concurrent AI work can limit it even at 320x240. The camera clock remains at the known working 20 MHz rather than increasing sensor clocks blindly.

Stream and snapshot responses permit anonymous cross-origin image access, and the page requests the image with `crossorigin="anonymous"`. This allows a future browser model to read pixels from the port-81 camera feed through canvas even though the control page uses port 80. Crop or resize the newest frame to the selected model's input and keep inference independent of the preview rate; do not build a backlog of inference requests.

To isolate camera capture from the browser and Wi-Fi, select **Turret camera > Run camera-only capture diagnostic** as well as enabling the camera. This diagnostic initializes the camera, attempts three captures, logs each frame's dimensions and byte count on success, and skips servo/Wi-Fi/web-server startup. Disable the diagnostic option afterward to return to normal turret operation.

The control page source is `components/web_ui/index.html`. Its checked-in `index.html.gz` is the gzip-compressed asset embedded in firmware; regenerate it after editing the HTML with `python -c "import gzip,pathlib; p=pathlib.Path('components/web_ui/index.html'); pathlib.Path('components/web_ui/index.html.gz').write_bytes(gzip.compress(p.read_bytes(), compresslevel=9, mtime=0))"`.

This board is marked N16R8, so the firmware needs 16 MB flash and octal PSRAM enabled. `sdkconfig.defaults` contains those defaults for a fresh configuration. For an existing `sdkconfig`, verify **Serial flasher config > Flash size** is 16 MB and **Component config > ESP PSRAM** is enabled in octal mode at 80 MHz, with PSRAM available to the heap. OV5640 JPEG capture needs PSRAM. The diagnostic uses the same QVGA JPEG, two frame buffers, and 20 MHz XCLK capture configuration. The page limits the displayed preview width to 640 CSS pixels; this affects only its on-page display size, not the camera capture resolution or stream data.

After building and flashing, open the control page at the ESP32's LAN address. The page, `/control` WebSocket, and read-only `/api/base` status endpoint use port 80; MJPEG and diagnostic JPEG snapshots use port 81. The camera and controls are unauthenticated and available to devices that can reach the ESP32 on the local network; do not expose it to the public internet.

## Build and flash

Run these commands from this project directory in an ESP-IDF v6.0 environment:

```powershell
idf.py set-target esp32s3
idf.py menuconfig
idf.py build
idf.py -p COMx flash monitor
```

Replace `COMx` with the board's serial port. Keep the servo unloaded and clear of mechanical stops during the first test.

### Web connection recovery

Base commands are sent immediately through `/control`, in order, without waiting for acknowledgements. There is no 250 ms browser heartbeat, 450 ms request abort, or single pending-command slot. The ESP32 acknowledges applied angle-percent commands; the page does not claim physical movement has been verified. Reconnection starts at neutral and never replays a held direction. Losing focus, hiding the page, or navigating away sends stop; hidden pages also close their control connection. A new controlling page takes over at neutral and the previous page stops reconnecting automatically, preventing multiple tabs from repeatedly stealing control.

The firmware retains a fixed 10-second maximum motion per press and TCP keepalive to detect broken connections. An idle connected page has no movement timer running. Short duplicate movement commands do not refresh the maximum run limit. Wi-Fi power saving is disabled to reduce receive latency, which increases power use. Socket I/O still has a finite deadline so broken clients cannot hold a server task indefinitely; removing that deadline would make hangs worse.

The camera uses native MJPEG image loading, without JavaScript multipart parsing, Blob URLs, or a browser frame timeout watchdog. Capture failures and invalid frames reset the driver so the next request can initialize it again. A failed network send returns the camera frame and ends that stream without resetting the sensor. Stream termination is also reported over the control WebSocket, so a clean end can reconnect even when the browser does not emit an image error. Each stream has a unique ID; stale termination notices cannot restart a newer stream. Retries wait one second and continue until the user stops the feed or hides the page. Losing the control connection pauses video; reconnecting restores video at neutral without replaying movement.

Run the browser control regression checks without building firmware:

```powershell
Get-Content -Raw tests/web_ui_controls.cjs | node
```
