# WiFi settings in flash, and booting without an SD card (fork design notes)

Base: jomjol/AI-on-the-edge-device tag v16.1.0. Fork-only work; nothing goes upstream.
A sibling branch (card layout work) adds, on the same v16.1.0 base:
- A LittleFS "settings" flash partition mounted at /sdcard/config (holds config.ini,
  reference images, certs). Mount code lives in that branch, not this one.
- Card partition mounts, preallocated log/image writers, remote syslog, a built-in
  "card missing" page for the "/*" file handler.
This branch must merge cleanly with it: keep edits small and local, do not touch
partitions.csv, the SD mount code in Init_NVS_SDCard beyond what is listed below,
ClassLogFile, or the html/file server handlers except where listed.

## Paths
- WLAN_CONFIG_FILE           -> "/sdcard/config/wlan.ini"  (flash copy, master)
- WLAN_CONFIG_FILE_CARD      -> "/sdcard/wlan.ini"         (card copy, import source)

## Combined with the card layout (branch "combined")
- /sdcard/config is the LittleFS settings partition in flash, so WLAN_CONFIG_FILE is in flash.
  /sdcard is card partition 2 (FAT32, writable), so WLAN_CONFIG_FILE_CARD is the top of
  partition 2, where the import can delete it. Partition 1 (/sdcard/ro) is read only.
- If the settings partition is not mounted, /sdcard/config/... would resolve to card partition 2
  (VFS longest prefix). Then the flash copy counts as unavailable (WlanFlashCopyAvailable()): it
  is not read or written (also not by the setup access point form or a hostname / RSSI change),
  and the card copy is used as is, not imported and not deleted.
- tools/sdcard/prepare_sdcard.py puts an old card's (or --config-dir's) wlan.ini at the top of
  partition 2, never into config_seed/ on the read-only partition 1. The first-boot seeding of
  the settings partition from config_seed/ skips wlan.ini and its copies (and logs a warning if
  a seed holds one), so WiFi settings only reach flash through the import rule below.
- Card state flags: SYSTEM_STATUS_SDCARD_MISSING (0x20) = no card or the card does not answer.
  SYSTEM_STATUS_SDCARD_CHECK_BAD (0x08) = the card answers but a partition is missing or not
  mountable, or the read-only card check failed. Never both. The card is "usable" only with
  neither flag and all three partitions mounted; the card-only boot steps, LogFile file writes,
  the preallocated text logs / image stores (storage_service) and /ota staging need a usable card.
  The settings partition does not depend on the card: migrateConfiguration() runs whenever it is
  mounted, and MQTT without the flow reads config.ini and the certificates from flash, so it also
  starts with no card.
- "/" and the other web pages: without card partition 1 the built-in storage page (503) is served
  (partition state, links to the API, /ota_direct). With partition 1 but a critical error the
  error page above is served.
- Remote syslog and the RAM log ring (/api/v1/log/recent) work with or without a card. The day
  logs in the card's preallocated slots (/api/v1/log, /api/v1/log/days, /log, /data) and the saved
  round images (/api/v1/images, /api/v1/image) need a usable card (503 otherwise): ClassLogFile
  only appends to the message / data slots with neither card flag set, and storage_service is not
  started without a usable card, so nothing is written to a missing or failed card.
- Setup work files (upstream /sdcard/img_tmp) are in /sdcard/img/tmp (card partition 3), only made
  with a usable card. The URL /img_tmp/raw.jpg is served from RAM or, without the flow, by the plain
  camera capture, so it needs no card.
- The setup access point's file upload only writes to the settings partition (/sdcard/config) when
  the card is missing or failed the card check.
- The card copy (and its .tmp / .bak) is only read or deleted while card partition 2 is mounted (or a
  stock card is mounted read only at /sdcard) and the card has not stopped answering
  (WlanCardCopyAccessible: sd_partitions state only, never a card access). It is only written (setup
  access point form fallback, hostname / RSSI threshold change while the card settings are on trial)
  when the card also passed the boot card check (WlanCardCopyWritable: no SDCARD_MISSING /
  SDCARD_CHECK_BAD). On a dying card the flash copy alone changes.
- WiFi settings never come from a ZIP: unzip_new() / unzip() skip wlan.ini and its copies (e.g.
  config-initial/wlan.ini), which would land on the flash copy without the import rule.

## WiFi driver calls (stay as in stock v16.1.0)
A board set up through the setup access point lost about half of its pings (41-1255 ms) and HTTP
took 2-30 s, at RSSI -44, with nothing in the log; stock v16.1.0 is fine on the same board and
build settings. The fork then called esp_wifi_set_storage(WIFI_STORAGE_FLASH) and
esp_wifi_set_config(WIFI_IF_STA) on the connected station right after the first IP address
(confirmation of unconfirmed settings, card import), to put the proven settings into the driver's
NVS at once. Stock never reconfigures a connected station. Rules now:
- esp_wifi_set_config / esp_wifi_set_storage / esp_wifi_set_mode are only called while the station
  is not started: in wifi_init_sta() before esp_wifi_start(), and in wifi_switch_settings() /
  wifi_restart_active() after esp_wifi_stop() (fallback between settings that have no IP yet).
  WlanDriverStaConfigStored() only runs before wifi_init_sta() (init, probe, deinit).
- esp_wifi_set_storage is only called when the mode changes (RAM for settings on trial or
  unconfirmed, back to flash on a switch to other settings): a boot with confirmed flash settings
  or driver settings makes no set_storage call at all, as in stock.
- No power-save, protocol, bandwidth, country or TX power call anywhere (driver defaults, as stock),
  with one diagnostic exception: `GET /api/v1/wifi?ps=none|min|max` calls esp_wifi_set_ps on
  the running station, for A/B tests of power saving without a rebuild. Runtime only: not stored,
  lost at reboot (the driver default WIFI_PS_MIN_MODEM again). It is a state change, so with basic
  auth off the Host header must name this device (basic_auth_host_ok(), as /reboot); other values
  get 400. Caveat: it is a GET, so with basic auth off any web page open on a PC in the LAN could
  trigger it (an image or link to the device's IP address passes the Host check; no CSRF token).
  The effect is mild and temporary (power save mode until the next reboot, logged at INFO).
- wifi_init_sta() order as stock: esp_netif_init, default event loop, default STA netif,
  esp_wifi_init(WIFI_INIT_CONFIG_DEFAULT), event handlers, set_mode(STA), set_config (same fields:
  all-channel scan, sort by signal, roaming fields only with WLAN_USE_MESH_ROAMING, which is off),
  esp_wifi_start, hostname + mDNS. Fork additions in between, all before esp_wifi_start: reading the
  driver's stored STA settings (esp_wifi_get_config), set_storage(RAM) for settings on trial, and
  the static IP / DNS settings (stock sets them around esp_wifi_init; same netif, same effect).
- GET /api/v1/wifi (JSON, no SSID / password / BSSID): RSSI, channel, the AP's HT secondary
  channel (`ap_second_channel`, from its beacon) and the one esp_wifi_get_channel() reports
  (`channel_second`), negotiated phy mode, AP b/g/n flags, protocol bitmap, channel width in use
  (`bandwidth_in_use`, from the negotiated phy mode) and as configured (`bandwidth_configured`,
  esp_wifi_get_bandwidth(): the driver default HT40 even when the AP runs 20 MHz, so it is not what
  the link uses), power-save mode (esp_wifi_get_ps, its result by name and code), listen interval,
  PMF flags, counters of esp_wifi_set_config / esp_wifi_set_storage calls since boot and of those
  made while connected (must stay 0), disconnect events and the last reason, internal heap free /
  largest block / minimum, PSRAM free, uptime and the uptime of the first IP. The same numbers are
  logged once (INFO) 60 s after the first IP address (task wlan_diag).
- Two traps of this build, both fixed in the diagnostics: the ROM printf (CONFIG_NEWLIB_NANO_FORMAT)
  has no 64-bit conversions, so `%lld` / `%llu` / PRIu64 printed "ld" / "lu" (uptime_s was invalid
  JSON, /api/v1/storage counters read "lu", and image index lines on card partition 3 started with
  "ld," and were skipped): 64-bit values go through fmt_int64.h. And CONFIG_ESP_ERR_TO_NAME_LOOKUP=n
  makes esp_err_to_name() return "UNKNOWN ERROR" for every code, ESP_OK included (the old
  power_save_get_result): the diagnostics use diag_err_name.h.

## Bench diagnostics (WiFi packet loss)
A bench build (for now: the FreeRTOS run time counters cost app size and an esp_timer read per
context switch, see code/sdkconfig.defaults) has two more endpoints, code/main/server_diag.cpp:
- GET /api/v1/tasks[?window_ms=N]: per task the CPU time in an N ms window (default 1000, 0..10000;
  0 = since boot, wraps every 71.6 min) as `run_us` and `cpu_permille` (of one core), core affinity,
  current / base priority, state and `stack_min_free_bytes`; per core the idle share. The request
  holds httpd for the window. Counters advance at context switches: a task that never leaves the
  CPU in the window is under-counted.
- GET /api/v1/diag: without parameters it only reads: camera (initialised, XCLK frequency
  configured and as the LEDC timer runs, XCLK GPIO / LEDC timer / channel / duty, frame buffers,
  PWDN GPIO), SDMMC host (requested and real clock, bus width configured / in use, host and slot
  flags, pull-ups, pins), flash LED (GPIO, LEDC timer / channel / frequency / duty, whether it
  shares SD D1: not in the 1-line mode this build uses), mDNS, SNTP, heap, uptime. Parameters
  switch parts off until reboot (camera=init undoes camera=deinit); guarded as /api/v1/wifi?ps=
  (basic auth, else basic_auth_host_ok()); all values are checked before anything changes (400);
  they run in the order camera, xclk_mhz, camera_idle, wake_settle_ms, burst, sd, led, mdns, sntp,
  and `actions` gives each result and error code. The `camera` object also shows the XCLK setting
  (`xclk_mhz`, from config.ini `xclk_mhz_config`, diag `xclk_mhz_override`, `xclk_mhz_running`: 0
  while stopped or asleep), the PWDN level and `idle_power_down` (`mode` in force, config /
  override, driver up, `asleep` (no / light / full), running streams, settle time, wakes, light
  wakes, light wakes that fell back to a re-init and of those the ones where the sensor had lost its
  registers (`light_wake_regs_lost`), wake failures, power-downs since boot, last and longest wake in
  ms, `preview_pending`, `reboot_guard`); `heap_dma_largest` is the largest free DMA-capable block (a
  full wake needs 32 KB):
  - `camera=deinit`: waits for a running capture (camera lock, up to 20 s; else ESP_ERR_TIMEOUT and
    nothing changed), then esp_camera_deinit() (I2S DMA, frame buffers, XCLK LEDC channel) and the
    XCLK LEDC timer paused. Until `camera=init`, every capture (flow round, /capture, /stream, ...)
    fails with one log line and no reboot; the flow rounds go on with an empty image.
    `camera=init`: under the camera lock, PowerResetCamera() + InitCam() as at boot, then one frame
    grab; the configured sensor settings are applied again. Every esp_camera_fb_get() / fb_return()
    pair, sensor access and init / deinit holds the camera lock, so neither can free the driver under
    the flow task.
  - `xclk_mhz=8|10|20`: camera clock until reboot (wins over config.ini CamXclkFreq and the reboot
    guard). A running camera is re-initialised at once (`"applied":"now"`), a powered-down one uses
    it at its next wake (`"next_wake"`, a light sleep then wakes the full way).
  - `camera_idle=off|light|full`: idle power-down mode until reboot (wins over config.ini
    CameraPowerDownIdle and the reboot guard). A sleeping camera is woken first; `light` / `full`
    then power it down at once in that mode (unless a stream runs); `off` leaves it running, as in
    stock v16.1.0, for A/B tests. `on` (older bench scripts) means `light` here (in config.ini `on` and
    `true` mean `full`).
  - `wake_settle_ms=auto|0..10000`: wait from a wake to the first frame, until reboot (auto: 1000 ms
    at 20 MHz, scaled by 20 / XCLK MHz: 2000 ms at the default 10 MHz, 2500 ms at 8 MHz).
  - `burst=1..30`: N frames back to back under the camera lock (wakes the camera first, no settle
    wait, no flash LED, powered down afterwards if the idle power-down is on): `wake_ms`,
    `total_ms` and per frame the esp_camera_fb_get() time and JPEG size; for pinging during
    captures. The first frame can be one queued before (about 0 ms). Stops at a missing frame (4 s).
  - `sd=unmount`: under the card lock (waits up to 30 s for a card access): the card is marked
    failed (partitions read as unmounted, FatFS calls fail with STA_NOINIT, raw I/O refused; no
    flush, no card writes), SDMMC host deinit (card and module clock stopped), the slot's pins reset
    to GPIO inputs (CLK, CMD, D0, D3; D1 / D2 only in 4-line mode): no SDMMC signals on the pins.
    FatFS volumes, VFS paths and the card structure stay allocated (a task inside FatFS gets errors,
    not freed memory). If the card stays busy for 30 s: ESP_ERR_TIMEOUT, the card is disabled but
    the host keeps running; `sd=unmount` again finishes it. Until reboot.
  - `led=off`: flash LED LEDC channel stopped (output low) and its timer paused; from then on
    Camera.LightOnOff() does nothing (the flow and /lighton cannot turn it on), until reboot.
  - `mdns=off`: mdns_free(); `sntp=off`: esp_netif_sntp_deinit().
  - httpd cannot be switched off (it serves the request).

## Camera idle power-down
Bench result (22 Dec 2026, ESP32-CAM AI-Thinker, OV2640, AP on channel 6): with the camera
initialised and idle (XCLK 20 MHz on GPIO0, one frame buffer, nothing reading frames) WiFi lost
25-75 % of pings (RTT 1.3-1.6 s); after `camera=deinit` 0-1 %. CPU load and the SD card made no
difference. Stock v16.1.0 initialises the camera once at boot and leaves it running the same way.

### Bench results with the power-down (build 4bed242, 22 Dec 2026)

Same board and AP, 200 pings per run:

| Camera between captures | XCLK | Pings lost |
|---|---|---|
| `full` or `light` power-down, idle and during capture bursts | 20 MHz | 0 of 1,600 |
| always on (`off`) | 20 MHz | 66.5 % |
| always on (`off`) | 10 MHz | 0 %, 0 % (two runs) |
| always on (`off`) | 8 MHz | 0 %, 0 % (two runs) |

- `light` never worked on this OV2640: 70 of 70 light wakes fell back to a full re-init
  (`light_wake_regs_lost` 70). Serial: `PID 0x26 VER 0x42 IMAGE_MODE 0x00`, then `camera light wake
  failed (0x103, sensor registers lost)`: the sensor answers after PWDN but its registers are back
  at their reset values. With the fallback a light wake took about 466 ms, a `full` wake about
  337 ms.
- `/capture` at 20 MHz, camera awake while the JPEG was sent over HTTP: both pictures truncated
  (5,645 bytes received of about 12.6 KB, 11.8 s, httpd send error 11). At 10 and 8 MHz complete in
  2.6-3.1 s.

So the defaults are `CameraPowerDownIdle = full` and `CamXclkFreq = 10` (stock: 20 MHz, camera
always on), the reboot guard's fallback runs the camera always on at 10 MHz, and /capture powers
the camera down before it sends the picture (below).

### Behaviour

Between captures the camera is powered down (config.ini [TakeImage] `CameraPowerDownIdle` =
`off`, `light` or `full`, default `full`; older files: `true` and `on` = full, `false` = off;
anything else: a warning and full; the setup page reads old values the same way). Every capture
(flow round, /capture, /img_tmp/raw.jpg, /save, reference image pages, burst, /stream) and every
sensor setting wakes it under the camera lock. The flow task powers it down after the capture, after
config.ini is read and after the boot check; /stream keeps it awake until it ends.

`light` (not recommended on the OV2640: see the bench results above; it would keep the driver, its
I2S DMA buffer (32 KB internal DMA memory), PSRAM frame buffer, task and SCCB allocated, so years of
captures do not fragment the heap, if the sensor kept its registers in power-down; kept for other
sensors and bench comparisons):
- power-down: cam_stop() (VSYNC interrupt off, I2S receive and DMA stopped; done twice 20 ms apart,
  as the driver's task may start one more frame from a VSYNC event queued just before), PWDN (GPIO32)
  high, XCLK LEDC channel stopped with GPIO0 held low (camera_disable_out_clock()), XCLK LEDC timer
  paused.
- wake: timer resumed, XCLK channel configured and started (camera_enable_out_clock(), at the XCLK in
  force), PWDN low, 20 ms; then a check over SCCB: the sensor ID (OV2640: PIDH 0x26) and, for the
  OV2640 in JPEG mode, the DSP register IMAGE_MODE (0xDA) still has JPEG_EN set as esp_camera_init()
  left it, i.e. the registers survived the power-down (the OV2640 datasheet says a hardware
  power-down keeps them; `light_wake_regs_lost` counts the times it did not: on the bench board
  every time, see above). The sensor settings
  are then applied again through the setters anyway (cheap: about 100 ms), then cam_start(). A
  failed check (or another XCLK in force) falls back to the full wake below. If no frame comes after
  a light wake, the capture re-initialises the driver (full wake) once and tries again.
- measured wake (always with the fallback to a full re-init) about 466 ms; the first frame comes
  after the settle time as below.

`full` (default): esp_camera_deinit() (I2S DMA, frame buffers, task, SCCB driver freed, XCLK channel
stopped with GPIO0 low), timer paused, PWDN high. Wake: PWDN low, esp_camera_init() (the boot path:
XCLK, SCCB probe with a PWDN pulse, sensor reset and register table, frame buffer), then the
settings. Measured wake about 337 ms. A failed full wake is tried once more after a PWDN reset
(100 ms high). The 32 KB internal DMA buffer is allocated again at every wake (`heap_dma_largest`
in /api/v1/diag shows the largest free block).

esp32-camera is a submodule, so two of its target/esp32/ll_cam.c habits are corrected at link time
(`-Wl,--wrap`, jomjol_controlcamera/CMakeLists.txt, wrappers in ClassControllCamera.cpp):
ll_cam_deinit() calls gpio_uninstall_isr_service(), which would remove the GpioHandler's GPIO
interrupt handlers at every full power-down: skipped there, the camera only removes its own VSYNC
handler and the shared service stays installed (the next init gets ESP_ERR_INVALID_STATE from
gpio_install_isr_service(), ignored by the driver, one console line). And ll_cam_config() enables
the I2S0 peripheral clock at every init without a matching disable: the disable is added at
ll_cam_deinit().

Settings after a wake: the CCstatus settings (setSensorDatenFromCCstatus() and SetQualityZoomSize():
frame size, quality, brightness / contrast / saturation, sharpness, special effect, AEC / AGC / AWB
and their values, mirror / flip, zoom window). Exception, the setup page preview: `test_take`
applies the preview settings (CFstatus) and powers the camera down; the browser's
/img_tmp/raw.jpg capture wakes it and a wake applies the preview settings again while the preview is
pending. The saved settings come back at the next flow round, /capture or /stream (they apply
CCstatus when `changedCameraSettings` is set, as stock), which also ends the pending preview.

The frame is taken only `settle_ms` after the wake (1000 ms at 20 MHz, scaled by 20 / XCLK MHz, so
2000 ms at the default 10 MHz and 2500 ms at 8 MHz: the frame rate follows the clock, so auto
exposure needs the same number of frames), so exposure, gain and white balance have settled; the
flash LED wait (WaitBeforeTakingPicture, 0 to 10 s; 0 in config.ini means 2 s) counts towards it,
so flow rounds pay the wake and the rest of the settle time beyond the flash wait. /stream waits the settle time
before its first frame after a wake. The first frame of each capture is dropped as before
(fb_get / fb_return / fb_get): after a light wake it can be one queued before the power-down.
Measured values are in /api/v1/diag (`last_wake_ms`, `max_wake_ms`).

Camera off before the picture is used: the capture paths that hand the picture on copy the JPEG
out of the camera's frame buffer into a PSRAM buffer, return the frame buffer and power the camera
down (as after any capture: idle mode, a running stream and a camera switched off via diag are
respected) before the bytes are used:
- /capture, /capture_with_flashlight and /img_tmp/raw.jpg (CaptureToHTTP()): the camera lock is
  released too, then the copy is sent over HTTP, so the camera is off during the network transfer
  (at 20 MHz with the camera awake for the send the bench got truncated pictures, above).
  CaptureToHTTP() owns the flash LED: /capture_with_flashlight passes its `delay` (default 2500 ms;
  `delay=0` becomes 1 ms, i.e. flash on with no wait of its own; at most 10000 ms,
  CAPTURE_FLASH_DELAY_MAX_MS: see "Flash wait cap" below) and CaptureToHTTP() switches the
  flash on under the camera lock after the wake, waits the delay before the grab (it counts towards
  the settle wait) and switches it off right after the grab, before anything is sent, also when the
  grab fails. Before, the handler switched the flash on before taking the camera lock (before the
  wake) and off only after the send.
- flow rounds (CaptureToBasisImage()): the camera is off before the JPEG is decoded. The flow's
  own network I/O (MQTT, InfluxDB, webhook publishing; the MQTT status line for each step is
  published before the step starts) all comes in later steps, after this one has returned, so it
  never ran with the camera awake; what did run with it awake was the JPEG decode and the traffic
  of other tasks meanwhile (web server, the MQTT client's own task: e.g. the broker's PUBACK for the
  "Take Image" status published just before the capture). The flash LED goes off with the camera.
  A flow capture without a picture (any result but ESP_OK: a first failed wake, camera switched off
  via diag or not initialised, camera lock busy, no raw image buffer, or a decoded picture whose
  size differs from the raw image's, e.g. after the camera resolution was changed without a reboot:
  the raw image is allocated at start, so the new size needs a reboot) skips the rest of the round
  and does not count as a round with an image for the wake reboot guard (FlowRoundDone() reads
  and clears the capture's result, so each capture counts at most once). No partial or mixed
  picture is copied (a picture of the raw image's size is copied whole with one memcpy; the
  RGBImageLock() / RGBImageRelease() around it are advisory only, as everywhere in CImageBasis:
  nothing sets its lock flag, so they neither lock nor wait, and rawImage is only used by the
  flow task during a round). Lasting
  "no picture" states are visible at the default LogLevel 1 (errors only): the size and buffer
  problems are logged once at ERROR until they clear (picture size differs from the raw image, the
  camera's size differs from the one allocated at start, raw image buffer too small); and every
  skipped round ends with the status `No camera image (round skipped)` (status page /statusflow
  and MQTT `<main topic>/status`) in place of `Flow finished` (both count as "round ended" for the
  status checks: first-round wait on /value?full, alignment mark update in /editflow). A skipped
  round also publishes `No camera image (round skipped)` to each number's MQTT error topic
  (`<main topic>/error`, or `<main topic>/<number>/error`; the topics the Home Assistant "Problem"
  sensors read, as MQTT without the flow does), with the [MQTT] retain setting; the next round with
  an image publishes the reading's own error text over it (`no error` when the reading is fine,
  also where the post-processing left no text). Until a round with an image has ended since boot,
  /value?full shows "No camera image yet" with the current state instead of empty values and ROI
  tables (before the first round has ended it still asks to wait for it). The status (`aktstatus`
  and the one with the time) is written by the flow task (and by InitFlow() when the /doinit
  handler runs it) and read by the web server tasks: it is now copied under a small mutex (getActStatus() / getActStatusWithTime() return
  copies; before, a pointer to the string the flow task was changing). The flow
  logs one WARN at the first skipped round of a streak and one WARN "Camera image again after N
  skipped round(s)" when an image comes again (before, one WARN every skipped round). The raw image
  is no longer blanked before every capture (a picture overwrites all of it); after a skipped
  round it is blanked (one memset), so /img_tmp/alg.jpg shows a black image after a skipped round,
  not the last round's aligned (possibly flipped) image. During a capture it still shows the
  previous round's image (stock blanked it before every capture, so stock showed black then).
- No PSRAM for the copy (one warning with the free memory): the old way, the bytes are sent or
  decoded from the frame buffer with the camera awake and the lock held.
- CaptureToFile() (/save) writes the frame buffer to the card with the camera awake (no network).

Flash wait cap: every capture that waits with the flash LED on before the grab does so with the
camera lock held, so the wait is capped at CAPTURE_FLASH_DELAY_MAX_MS (10000 ms,
camera_wake_check.h). WaitBeforeTakingPicture (seconds) is capped once where it is read: config.ini
[TakeImage] and the setup page's `waitb` store at most 10 s (WAIT_BEFORE_PICTURE_MAX_S; a negative
value is stored as 0, i.e. no flash wait as before; 0 in config.ini still means 2 s), with one
ERROR naming the setting, the value and the cap, so a mistyped value such as 600 cannot hold the
camera for 10 minutes. The value is parsed with strtol() (a huge number saturates; std::stoi()
would have aborted, the firmware has no C++ exceptions), and the flow converts it to ms after the
cap (no int overflow for absurd values). The setup page's input has max="10". Inside CCamera
CaptureToHTTP() (/capture_with_flashlight `delay`), CaptureToFile() (/save `delay`, before
uncapped) and CaptureToBasisImage() (flow) cap their delay again as a quiet safety net
(ClampCaptureDelay(): one WARN only when the capped input value differs from the last one logged,
not per call or per round); the /capture_with_flashlight and /save handlers cap the query value
the same way before passing it on.
- /stream keeps the camera awake for the whole stream (frames sent straight from the frame buffer).

Demo mode: the demo image now only stands in for the frame while it is used; the frame buffer's
own pointer and length are put back before it is returned (esp_camera_deinit(), i.e. every full
power-down, frees that pointer: before, it would have freed the demo image buffer).
Demo mode needs demo pictures of the configured ImageSize's size: the raw image is allocated at
ImageSize, and a decoded picture of another size is not copied (see above), so every such round is
skipped, with one ERROR line per boot naming the demo picture's size and the raw image's (latched:
not logged again when demo pictures of the right size come between them).
Demo mode starts only when it can run: CCstatus.DemoMode is cleared when [TakeImage] is read (also
on a reload without the Demo line) and set only by useDemoMode() after the demo buffer is there
and `files.txt` listed at least one file (empty lines skipped, CR LF and a last line without a
newline handled; the list is read anew on a reload, the buffer kept). Before, `Demo = true` set
it whatever happened, so an empty or missing list divided by zero in loadNextDemoImage(), which
now also returns false without a list or buffer. A demo picture larger than the buffer no longer
leaves its file open. The bundled demo
pictures (sd-card/demo) are 640x480, so demo mode needs ImageSize VGA (the default). Before, a
picture of another size was cropped to the smaller of the two (or copied into the top-left corner
of a larger raw image, the rest black) with one WARN; such a picture was never read correctly.

Failures (these cameras run unattended for years): a flow capture whose wake fails (all tries) or
that gets no frame right after its wake skips the round (one log line with the free DMA memory and
PSRAM free / largest block; the rest of the round is not run, nothing is read or published from an
empty image). The next round tries again; a second failure in a row reboots (as stock does for a
camera that gives no frame) and counts the reboot in RTC memory (magic + check value; random after
power-on, then 0; the record is valid only with its magic, its check value and a count of at most
100). Just before that reboot (before its log line) it also sets a guard-reboot flag in RTC memory,
which every boot reads and clears first thing in app_main; such a reboot is a guard reboot. A wake
can also fail by crashing the board (ESP32-CAMs brown out when the camera powers up; a panic or
watchdog in the driver), which sets no flag. So a wake-in-progress marker in RTC memory is set
while a wake runs (light wake, both full-wake tries, the sensor settings; the runtime re-inits: a
camera clock change at runtime (its driver init and sensor settings, not its log lines) and
/api/v1/diag camera=init; and the first frame grab after a wake or (re)init, on any capture path:
flow, /capture, CaptureToFile, /stream's first frame, the diag burst, the camera test; not the
settle wait before it) and cleared when it ends. The first grab is tracked on its own (set by a
wake, the camera init and a clock-change re-init; cleared by the next grab on any path, with a
frame or not), so a camera test or diag burst right after a wake also ends it for the next flow
capture. Card log writes made inside a failing wake (its warning and error lines) are within the
marker's scope too, so a crash in such a write counts as a crash in a wake. A crash reset (panic,
interrupt / task / other watchdog, brownout) that was not a planned reboot, with that marker set,
raises the count by one at the next boot (one WARN at boot, in any mode) and counts as a guard
reboot for that boot. The count stops rising at 100. After 2 guard reboots or crashes in a wake in
a row (any mix of the two) the next boot runs the camera always on at 10 MHz (fallback: idle
power-down off, one WARN at boot; /api/v1/diag overrides still apply). 10 MHz is the fallback clock
because a camera always on at 10 MHz lost no pings on the bench (20 MHz: 66.5 %); /api/v1/diag
`reboot_guard` shows it as `fallback_xclk_mhz`. A crash outside a wake does
not raise the count; with the count at 2 or more it boots into fallback instead of probation (a
backstop for a wake crash the marker missed, so an unrelated crash with that count also gives a
fallback boot). OTA: an OTA reboot (doRebootOTA(), which always restarts) is marked planned first,
before its confirm attempt, its log line and the camera de-init. /ota_direct that has to suspend the
flow task mid-round clears only the wake marker then (the flow may be stopped inside a wake), so a
backstop watchdog reset during the upload is not counted as a crash in a wake; it is still an
unplanned crash reset (with the count at 2 or more: fallback instead of probation), so a real crash
during the upload stays visible. Its restart at the end is marked planned. The rollback restart
(firmware not confirmed in time) is marked planned before it arms its backstop watchdog. After 288
flow rounds with an image or 24 h, whichever comes first, the configured setting comes back at
runtime (probation; the count is kept, so the next guard reboot goes straight back to fallback);
after the same period again the count is cleared. The period only advances in rounds with an
image: rounds and elapsed time are checked only at the end of a round whose capture gave a picture,
so while every round is skipped (no camera image) fallback or probation does not end, even after
more than 24 h. An ordinary reboot (config save, OTA, /reboot:
planned, no flag) in fallback or probation does not restart the fallback: the next boot resumes
probation (one WARN), and the probation period (288 rounds / 24 h) starts again at that boot. So
frequent ordinary reboots can keep the board in probation (idle power-down on, count kept) for
longer than 24 h. Two reboots that do not come from a wake are ordinary reboots too and so end a
fallback early (the next boot is probation): a capture that gets no frame from a camera that is
running (with the idle power-down off, as in fallback, this reboots at once as in stock) and a
failed CImageBasis::LoadFromMemory(). Outside fallback and probation a flow round with an image
resets the count. /api/v1/diag `reboot_guard` shows `fallback_camera_on` (this boot is in
fallback), `fallback_xclk_mhz` (the fallback's camera clock, 10), `probation` (probation now), `wake_reboots_at_boot` (the count at boot, after a wake
crash's raise), `guard_reboot_at_boot` (the flag was set: this boot follows a guard reboot),
`crash_reset_at_boot` (this boot follows an unplanned crash reset; it affects the boot only when
the count is 2 or more: fallback instead of probation), `wake_crash_at_boot` (that crash came
during a camera wake: the count was raised by one), `reset_reason_at_boot` (esp_reset_reason() of
this boot: 4 panic, 5 interrupt watchdog, 6 task watchdog, 7 other watchdog, 9 brownout, 3
software reboot, 1 power-on) and `flow_wake_fails_in_row` (flow captures in a row whose wake
failed, this boot). `wake_reboots_at_boot` is filled on every boot, also those that stop before
the camera starts (PSRAM failure). HTTP captures answer 500 and never reboot.

Known limits of the guard: a brownout deep enough to cause a real power-on reset (reset reason 1)
clears the count, the flag and the marker (RTC memory is not kept then), so a wake that pulls the
supply that far down is never counted and the board does not reach the fallback that way. A crash
during the boot-time camera init (before the first flow round) is not counted either: that init
runs without the wake marker (stock behaviour; the first frame grab after it is marked).

Camera clock: config.ini [TakeImage] `CamXclkFreq` (8, 10, 20 MHz, default 10; stock: 20). 16 MHz
is not offered: the 1-bit LEDC timer from 80 MHz APB would need the divider 80 / (2 x 16) = 2.5, a
fractional divider, i.e. a jittery clock (8, 10, 20 MHz divide evenly: 5, 4, 2). Some harmonic of
each of these clocks falls inside every 2.4 GHz channel, but on the bench a camera always on at 10
or 8 MHz lost no pings where 20 MHz lost 66.5 % (see above), so 10 MHz is the default and the
fallback clock; with the idle power-down the clock runs only during captures anyway. 20 MHz stays
selectable (shorter settle time: 1 s instead of 2 s). The cost of the default: the settle wait after
a wake is 2 s at 10 MHz instead of 1 s, so a /capture that wakes the camera takes about 1 s longer
than at 20 MHz. Existing config.ini files keep their values: one that says `CamXclkFreq = 20` or
`CameraPowerDownIdle = light` keeps it until it is edited; only a missing parameter takes the new
default.

Note: PowerResetCamera() (server_camera.cpp, also stock) does nothing: `#if CAM_PIN_PWDN ==
GPIO_NUM_NC` compares enum constants in the preprocessor, where both read as 0, so it always takes
the "no power down pin" branch. esp_camera_init() pulses PWDN itself.

## Removing the password from the card
After the import, the card copy and any leftover wlan.ini.tmp / wlan.ini.bak on the card are
overwritten with zeros over their full length (flushed and synced) and then deleted, so undelete
tools on a PC find no password in the freed clusters. Leftover temporary files found at boot are
handled the same way.

Limit: an SD card has its own controller with wear levelling. Overwriting a sector usually writes the
new data to another flash block inside the card and only marks the old block free; the old content
may stay in the card's spare blocks until the controller erases them, out of reach of the firmware
and of normal PC tools, but readable with chip-off or vendor tools. So treat a card that ever held a
wlan.ini as holding the WiFi password: put the WiFi settings on the card only for the first import (or
use the setup access point, which writes to flash directly), and wipe or destroy cards before
giving them away. Flash (LittleFS) copies are only deleted, never scrubbed: they stay in the device.

## Rules (decided by the owner, 21 Dec 2026)
1. WiFi settings live in flash beside config.ini. Flash copy is the master.
2. Import: if the card has /sdcard/wlan.ini, try to connect with it. Only after a
   successful connection (got IP), copy it to the flash path and delete the card
   copy once the flash copy reads back equal (no password stays on the card). A later wlan.ini on
   the card is treated as an update, same rule. If the card settings fail to
   connect within a timeout, fall back to the flash copy and leave the card file
   as is (log a warning).
3. If there is no flash copy and no card copy: fall back to the WiFi settings the
   ESP-IDF driver already keeps in NVS (default WIFI_STORAGE_FLASH;
   esp_wifi_get_config(WIFI_IF_STA) after esp_wifi_init). If that is empty too,
   behave as today (setup access point if ENABLE_SOFTAP, else status LED).
   A wlan.ini that is there but not usable (empty, empty or too long SSID, a password
   the parser refuses) counts as no wlan.ini here.
   While card settings are on trial the driver keeps them in RAM (WIFI_STORAGE_RAM), so
   its NVS copy stays the last good settings. After the import nothing is given to the
   driver at runtime: the next boot applies the flash copy (now the imported, confirmed
   settings) with WIFI_STORAGE_FLASH before esp_wifi_start(), which stores them in NVS.
   Until that reboot the driver's NVS copy is the previous one; nothing reads it at runtime
   (the fallback uses what wifi_init_sta() read at boot), so the only effect is that a
   flash copy lost before the next boot falls back to the older driver settings.
   If the card copy cannot be deleted (e.g. a write-protected or read-only card), the import
   does not finish: every boot finds the card wlan.ini again, tries it first and keeps it in
   RAM (WIFI_STORAGE_RAM), so the driver's NVS copy never gets the imported settings; it
   keeps the older settings until a boot runs with the flash copy alone (card removed, or
   its wlan.ini deleted on a PC).
   See "WiFi driver calls" below for why.
4. The open setup hotspot (ENABLE_SOFTAP) stays as it is today (open, no password). It also
   starts again for WiFi settings that never connected ("Unconfirmed WiFi settings" below).
5. Web UI writes (ChangeHostName, ChangeRSSIThreshold) go to the flash copy.
   A hostname that changes with the import is applied at once: mDNS, and with DHCP a
   lease renewal (dhcp_renew in the lwIP task) whose DHCP REQUEST carries the new name,
   keeping the IP address. Not esp_netif_dhcpc_stop() + start: that drops the IP address
   and every open connection. Most routers update the name on the renewal, some only on a
   new lease (next reconnect or reboot).
6. Never log the WiFi password or HTTP password (keep __HIDE_PASSWORD behaviour).

## Unconfirmed WiFi settings (setup form, read-only card copy)
Settings that reach flash without a trial connection could be well formed but wrong (typo in the
password, wrong SSID). They parse as usable, so the setup access point would never start again,
and the camera would be lost. So they are "unconfirmed" until they connect once:
- Marker: a block at the end of the flash wlan.ini (wlan_confirm.h/.cpp, pure, host tested):
  a comment line starting "; [device]", `unconfirmed = "setup"` (setup form, not tried yet),
  `"setup-tried"` (setup form settings that got no IP within the time limit of a boot) or `"card"`
  (read-only card copy), and for a read-only copy `readonly_card_tried = "<8 hex digits>"`
  (FNV-1a of that card file). The wlan.ini parser ignores both keys. The marker lives in the file
  it describes, not in NVS: it is written and removed atomically with the settings (temporary
  file + rename), so a power cut, an NVS erase, an erased settings partition or settings replaced
  by the card import can never leave it out of step with them.
- Set by: the setup access point form (flash copy only; the card copy it writes without a settings
  partition is always on trial anyway and can be edited on a PC), and the copy of a wlan.ini from
  the card's read-only partition 1 (ImportWlanFromReadOnlyCard / ImportWlanReadOnlyContent).
- Removed (confirmed) by: the first IP address with the flash settings (task_wlan_unconfirmed in
  connect_wlan.cpp, ConfirmWlanFlashCopy), and by the import of a card copy from partition 2,
  which only happens after that copy got an IP address (ImportWlanCardFile strips any marker the
  card file carries). Hostname / RSSI threshold rewrites keep the marker.
- Changed from "setup" to "setup-tried" (MarkWlanFlashCopyTried, WlanContentMarkTried) when the time
  limit below passes without an IP address: one write per form entry.
- While unconfirmed, the WiFi driver keeps the flash settings in RAM only (WIFI_STORAGE_RAM, like
  the card copy on trial), so its NVS copy stays the last proven settings. The confirmation only
  removes the marker in the file; the driver stores the settings in NVS at the next boot (applied
  with WIFI_STORAGE_FLASH before esp_wifi_start()), never while connected.
- Timeout: if no settings get an IP address within WLAN_UNCONFIRMED_AP_TIMEOUT_MS (10 minutes)
  of boot, counted per boot, and the flash copy is still unconfirmed, the device sets a request
  in RTC memory (magic + inverse, survives the software reset, not a power cycle) and reboots
  (doReboot). The next boot consumes the request in CheckStartAPMode() and, if the flash copy is
  still unconfirmed, starts the open setup access point (AP only, the existing softAP code). Its
  page says the stored SSID did not connect and offers the form again. The station is not tried
  while it runs; it reboots to try the flash settings (or new ones from the form) again after
  WLAN_SETUP_AP_RETRY_WINDOW_MS (10 minutes) without an HTTP request to its web server (only requests
  with the access point's IP address as Host, or none, count), and after WLAN_SETUP_AP_MAX_MS (30
  minutes) in any case. It is timed from requests, not from joined clients: phones join a known open
  network by themselves, so a phone near the camera would hold it there, even after the router is back.
  Once its form wrote new settings, it reboots to try them WLAN_SETUP_AP_SAVED_REBOOT_MS (2 minutes)
  after the last request (also the access point for no usable settings at all), unless the page's
  Reboot button or the cap comes first. So correct settings whose router was only down are tried
  again every 20 to 40 minutes until they connect.
- Like the first one, this access point is open and its form has no authentication (basic auth
  starts only with the station): anyone in range can set the WiFi settings while it runs. It
  only runs for settings that never connected.
- An IP address got with other settings (the card copy on partition 2, the WiFi driver's) ends
  the check for that boot without a confirmation and without the access point.
- Confirmed settings never fall back to the access point, whatever the router does: an outage
  only delays the connection (the driver keeps reconnecting).
- Read-only card copy: copied into flash if partition 2 has no wlan.ini and flash has no wlan.ini,
  or an unconfirmed one that this card file has not replaced before (readonly_card_tried differs)
  and that has had its try (WlanReadOnlyImportAllowed: not `unconfirmed = "setup"`, i.e. settings
  typed into the form are never replaced before a boot with them reached the time limit). Not on the
  boot that starts the setup access point for failed unconfirmed settings (SetupAPRequestPending),
  so its page shows the SSID that failed. The readonly_card_tried rule keeps settings entered in the
  setup access point after a read-only card file failed: the same card in the slot does not
  overwrite them at every boot. The form keeps the readonly_card_tried value. A confirmed flash
  copy is never replaced from partition 1, and the card is not read then. HTTP credentials of a
  replaced flash copy are kept if the card file has none.

### Recovery paths for wrong WiFi settings
1. Settings never connected (unconfirmed): wait 10 minutes after boot; the open setup access point
   "AI-on-the-Edge" starts (http://192.168.4.1); enter corrected settings, then reboot.
2. A card prepared with tools/sdcard with a corrected wlan.ini at the top of partition 2: tried
   first at every boot (confirmed or not), imported into flash after it connects, then scrubbed
   and deleted from the card. This also fixes confirmed settings that stopped working (e.g. a new
   router password).
3. A stock card (or a card from an older prep tool) with a wlan.ini on its read-only partition:
   replaces unconfirmed flash settings once (see above; settings typed into the setup access point
   only after they had their try), never confirmed ones.
4. Fallback over USB (docs/FLASHING.md, "Wrong WiFi settings"): erase the settings partition and
   NVS, then set up again (setup access point, or a card's wlan.ini). NVS must go too: the WiFi
   driver keeps the last proven settings there and would use them, so the access point would not
   start. This also removes config.ini (seeded again from the card's config_seed/) and the
   prevalue. It is the only way back for confirmed settings without a prepared card.

## No-card boot (owner's rule)
On SD card failure the device must still join WiFi and keep its API endpoints
working (/capture, /capture_with_flashlight, /stream, /json, /value, /sysinfo,
/metrics, /reboot, /info, /starttime, OTA, MQTT). Only the human web pages and
the scheduled capture + AI reading may stop. "Only script/API setup needs to work."
- Init_NVS_SDCard failure must not return from app_main. Set a new status flag
  SYSTEM_STATUS_SDCARD_MISSING (critical, so InitializeFlowTask is skipped by the
  existing gating) and skip card-only steps (log dirs, SDCardCheckRW, MakeDir,
  CheckUpdate, html version file, SDCardCheckFolderFilePresence,
  migrateConfiguration if config.ini missing). SDCARD_CHECK_BAD is never set
  together with SDCARD_MISSING.
- CheckOTAUpdate still runs without a card: it does not use the card. For a
  freshly OTA-flashed firmware (state pending verify) it starts the confirm task,
  which marks it valid once WiFi has an IP, the web server runs and the flow
  start settled, on the card and the no-card path alike (see "App rollback"
  below).
- A card that mounts but fails SDCardCheckRW (SDCARD_CHECK_BAD, the Mar-Jun 2026
  failure mode) is treated as unusable for MakeDir, CheckUpdate, the folder/file
  check, the html version check, migrateConfiguration (no rewrite of config.ini on
  a dying card) and the access point decision. LogFile skips its file writes for
  it too (as without a card): each write on a failing card can block the calling
  task, e.g. the single httpd task, for seconds.
- Camera/PSRAM init, time, WiFi, web server and all URI registration still run.
  Without config.ini, NTP starts with the defaults (pool.ntp.org, default TZ string).
- Access point (ENABLE_SOFTAP), with or without a card: only started if there are no
  usable WiFi settings at all (no usable wlan.ini in flash or on an accessible card,
  WlanFileConfigUsable(); none stored by the WiFi driver). A wlan.ini that exists but
  is empty, has an empty or too long SSID or a refused password counts as none: without
  driver settings wifi_init_sta() would stop the boot with no way back but the serial
  port. A missing config.ini does not start it (the device joins WiFi, the
  API runs, the flow is not started). Its form writes the flash copy directly (the
  card copy only when the settings partition is not mounted and the card is writable),
  replacing an unusable flash copy but keeping its HTTP credentials. It refuses (400) an
  empty SSID and a password that is not empty, 8-63 characters or exactly 64 hex digits.
  After the form wrote new settings the access point reboots 2 minutes after the page's last
  request, if its Reboot button was not pressed (see "Unconfirmed WiFi settings").
  Its page no longer offers the upstream "upload sd-card content" step.
  It also starts when the previous boot asked for it because unconfirmed WiFi settings got
  no IP address in time (see "Unconfirmed WiFi settings").
  Known gap: settings the parser accepts but the WiFi driver refuses at
  esp_wifi_set_config() (none known for STA today) still stop the boot when nothing else
  is there to fall back to.
- Status LED: the card init (SDCARD_INIT 1/2/3) and card R/W check (SDCARD_CHECK
  1/2/3) error codes blink a finite number of times (2 rounds), because boot
  continues and later codes (WiFi errors, access point) must still be shown. The
  missing card stays visible as status flag 0x20 and on the error page.
- StatusLED requests are no longer dropped while a code blinks: finite requests
  are queued (up to 4, a duplicate of a queued one is dropped, oldest dropped when
  full) and each is shown in full; an infinite request is a lasting state (latest
  wins) shown whenever no finite request waits, interrupted at once by any new
  request and resumed afterwards. StatusLEDOff() clears both and no longer deletes
  the LED task (which left a stale handle that blocked all later codes).
- Error code (status flag) 0x20 = SYSTEM_STATUS_SDCARD_MISSING: "SD card missing
  or not mountable, only WiFi + API available". Critical (flow not started).
- API without the flow / card: /img_tmp/raw.jpg falls back to a plain camera
  capture (like /capture), but only when no flow task is starting up (doInit,
  delayed start after a crash), which may use the camera: then it answers 503
  "Flow initialising"; /metrics sends the device metrics (no sequence metrics).
  Without a usable card (SDCARD_MISSING, SDCARD_CHECK_BAD or FOLDER_CHECK_BAD: the
  flow task is not started) the endpoints that start, initialise or need the flow
  reply 503 and never call InitFlow(): /doinit, /json, /value, /flow_start,
  /setPreValue(.html), /editflow?task=test_take|test_align|cutref (flow steps,
  card images) and the card copies of /editflow?task=copy (see below; its
  config.ini.new -> config.ini copy is flash only and needs no card). The text is "SD card missing: REST API <endpoint> not
  available" without a card, "SD card failed the card check: REST API <endpoint>
  not available" with a card that failed it, and "SD card failed the folder check
  (or config.ini missing): REST API <endpoint> not available" when a mandatory
  folder or file is missing (web pages, models, card folders, or config.ini / the
  settings partition in flash); /setPreValue.html is named as such. /doinit and
  /flow_start also reply 503 "Flow not available (critical error at boot): REST
  API <endpoint> not available" after any other critical boot error (PSRAM_BAD,
  HEAP_TOO_SMALL, CAM_BAD: first byte of the status flags), with which the flow
  task is not started either; normal boots, setup mode and the non-critical flags
  (CAM_FB_BAD) are not refused (jomjol_flowcontroll/flow_card_gate.cpp, host
  tests in jomjol_flowcontroll/test/host). /json and /value answer the same 503
  texts (card text, or "Flow not available (critical error at boot)") whenever
  the flow task was not started for one of these reasons; only a flow that is
  merely not started yet still gives 403 "Flow not (yet) started". Before, an
  unusable card let /doinit run InitFlow(), which must not set up the flow
  (model, MQTT/InfluxDB/webhook clients) on an unusable card, and /json, /value
  answered 403 "Flow not (yet) started". A missing config.ini sets
  FOLDER_CHECK_BAD (the folder check includes it), so /doinit is refused then
  too: upload config.ini to /config/ and reboot, as before; the boot log says so
  ("No /sdcard/config/config.ini: ... upload config.ini to /config/ and reboot")
  whatever other flags are set (it was only logged without a critical flag,
  i.e. never in the folder check case). /doinit keeps its "MQTT published
  without the flow" refusal as a defensive check (unreachable today: that
  publisher only runs after a critical boot error). /ota with a
  .zip/.bin replies 503 pointing to /ota_direct (also with a card that failed the
  R/W check); /editflow?task=data|tflite reply
  with an empty list, ?task=namenumbers with an empty string, ?task=cam_settings
  only changes the camera settings in RAM. The error page
  served for "/" without a usable card (missing, or failed the R/W check) only
  offers Reboot and mentions /ota_direct.
- /editflow?task=copy and ?task=cutref only use the files the setup pages need
  (server_path_editflow_copy / server_path_editflow_cutref in
  jomjol_fileserver_ota/server_path.cpp, host tests in its test/host); anything
  else answers 403, so they can no longer read or overwrite any /sdcard file:
  - copy: in= a file in /img/tmp/, out= a file in /img/tmp/ or a plain
    "<name>.jpg" directly in /config/ (the alignment markers); or exactly
    /config/config.ini.new -> /config/config.ini (saving config.ini, below).
    Copies out of /config/ are refused (no page makes them any more; the unused
    CopyReferenceToImgTmp() was removed).
  - cutref: in= a file in /img/tmp/ or a plain /config/<name>.jpg (the page
    cuts the markers out of /config/reference.jpg), out= and its "_org.jpg"
    each a file in /img/tmp/ only (never into /config/: the page copies the
    markers there afterwards with the copy task, which replaces them safely).
  - Each task answers exactly once and returns (copy and cutref no longer fall
    through to the busy answer of the flow steps); an unknown or missing task=
    answers 400 instead of no answer. The busy answer is now "Device Busy" for
    every task (it was "DeviceIsBusy" for test_take / test_align / cam_settings;
    edit_reference.html's preview accepts both, shows that the device is busy
    (a reading round, startup, or another setup action) while it retries, for
    up to 120 s, waiting for the reading round to finish, and shows an error
    answer, e.g. 500
    "Camera busy ...", as a failure instead of loading it as the image).
  - Refused copy / cutref requests (and cutref, test_take or test_align while
    a round runs or while the shared PSRAM is in use) log one WARN per minute
    per kind at most (five kinds: refused copy, refused cutref, and cutref,
    test_take, test_align each while busy or while the shared PSRAM is in
    use), and a copy that does not fit the settings
    partition (507) and a failed cutref (500) one ERROR per minute per kind at
    most, in the log file on the card, without the requested paths (those go
    to the serial console only, ESP_LOGI, never the card log), so repeated
    requests cannot wear the card; the lines in between are counted in the
    next line of that kind.
  - cutref, test_take and test_align run only while no round runs (setup mode,
    or the flow idle between rounds) and answer "Device Busy" (200) otherwise,
    and also when the shared PSRAM region is in use by another step (e.g.
    another cutref still running; logged as "shared PSRAM in use for <step>").
    Each checks idle -> claims the region -> checks idle again (a round that
    started in between: the claim is given back unused), so a round that starts
    during one of them finds the region in use and skips its capture (below).
    cutref and test_take claim it as "TakeImage" with their task as the holder's
    detail ("TakeImage (cutref)", "TakeImage (test_take)": test_take only while
    the preview settings go to the camera; its preview decodes nothing, so it
    also works without the region), test_align holds it as "Aligning
    (test_align)" for the whole alignment step, which runs in the web server's
    task on the flow's images (its own tmpImage is taken inside that hold). The
    region is reserved at boot, so this is never a lack of memory (not reserved:
    500 "Out of memory" for cutref and test_align). Every step
    is checked: cutting the marker out of in= (corner inside the image),
    loading the "_org.jpg" and writing out= (every write and the close; a
    partial file is removed); a failure answers 500 "CutImage failed: ..."
    instead of "CutImage Done", which the page treats as failure.
  - Who uses the shared PSRAM region (psram.cpp sharedMemoryInUseFor, and the
    task that claimed it) is read and claimed under a mutex: the flow task and
    the httpd handlers both claim it, and a std::string must not be read while
    another task assigns it. Only a claim that was obtained is given back: the
    TakeImage step, cutref, the alignment's tmpImage (CImageBasis
    sharedRegionOwner) and the tensor arena / model (CTfLiteClass) each keep
    whether their claim succeeded, and each release gives back only its own
    step's claim (any other is left as it is, with an ERROR). A round whose
    TakeImage step cannot claim the region (in use, or not reserved at boot)
    or whose picture would not fit it is skipped before the capture like a
    round without a camera image, instead of decoding into the heap (a failed
    decode reboots) or failing in the alignment (a failed step is repeated and
    reboots after 5 tries). The region holds the picture's JPEG decode by stb
    (three coefficient planes of up to ceil16(w) x ceil16(h) bytes each, the
    worst case for the cameras' sampling factors (4:4:4), plus the RGB output
    w x h x 3 + 1, plus 256 bytes of slack: about w x h x 6, psram_take_image_region_bytes(); baseline JPEGs, as the cameras give) and after it
    the alignment's tmpImage (w x h x 3). VGA 640x480 needs 1843502 of the
    region's 2182348 bytes; SVGA 800x600 (2899502) and up do not fit: such an
    ImageSize skips every round with an ERROR naming the size and the region
    (no reboot loop; choose VGA or smaller). The status of such a round names
    the reason: "No camera image (shared PSRAM in use for <holder>)", e.g.
    "TakeImage (cutref)", "No camera image (shared PSRAM not reserved)" or "No
    camera image (picture too large for the shared PSRAM)" (also on MQTT
    .../status and the error topics; all count as "round ended" like "No camera
    image (round skipped)"). One line at the start of such a streak (in use: a
    WARN, as a cutref or setup test overlapping a round is normal; the others an
    ERROR) and when the reason changes (with the count of rounds skipped for the
    previous one), then at most one per hour while it lasts. After more than 3
    rounds in a row with the region in use, one ERROR naming the holder; once
    such a streak lasts both one hour and more than 3 rounds, an ERROR and a
    reboot (doReboot(), a planned reboot:
    the camera wake reboot guard does not count it), the only way to get back a
    claim that is never given back. A skipped round blanks the raw image (the
    alignment's ImageBasis, /img_tmp/alg.jpg) as a round without a picture
    does, except while test_align holds the region (it works on that image).
    Without a TakeImage step (the alignment's image from a file, a test setup)
    the alignment checks the same for its tmpImage and ends the round without an
    image instead of failing the step. STBI gets region memory (buffers of 100000 bytes or
    more) only while the calling task holds the "TakeImage" claim; any other
    large decode (e.g. a marker template while the alignment holds the region
    for the tmpImage at its start) comes from the PSRAM heap. Host tests of the
    claims and of CImageBasis' buffer ownership through a simulated round (fake
    heap_caps_* counting every allocation and free, the real stb decoder):
    jomjol_image_proc/test/host.
  - An image loaded from a file or from memory (CImageBasis, stbi_load*) is
    freed again (it leaked before: every cutref leaked the cut marker's PSRAM
    buffer), with stbi_image_free(), which leaves a buffer inside the shared
    PSRAM region alone (the whole region, also after the step gave it back).
  - Paths are checked as written: exact "/sdcard/img/tmp/" or "/sdcard/config/"
    prefix (after the page path is mapped below /sdcard), no "//", no "." /
    ".." / '~' / '\\' / control or non-ASCII names, never a protected path
    (wlan.ini, slot files, ALIGNPAD.SYS). wlan.ini in any of the paths answers
    403 "Not allowed to use wlan.ini" (copy now as cutref did).
  - Each parameter must be present and fit (httpd_query_key_value ESP_OK): in=,
    out= at most 127 characters, cutref's x=, y=, dx=, dy= at most 9 (so the
    number cannot overflow), enhance= optional; else 400.
- /editflow?task=copy replaces its target only once the copy is complete
  (CopyFileReplace in jomjol_helper/file_copy.cpp: copy to "<out>.tmp", then
  rename over <out>, atomic in the LittleFS settings partition) and answers 500
  "Copy failed: ..." with the target kept when the copy fails (it always
  answered "Copy Done" before). The copy needs free room for both the target
  and "<out>.tmp" until the rename (a few KB for config.ini or a marker; a full
  settings partition makes the copy fail, target kept). When the copy into the
  settings partition fails for want of room (ENOSPC, reported by
  CopyFileReplace(in, out, &error)) it answers 507 "Copy failed: not enough
  space in the settings partition" (and logs that, one ERROR per minute at
  most); the pages then say "not
  enough room in the settings partition" (FileCopyOnServer keeps the status,
  FileCopyFailReason() in readconfigcommon.js). A leftover
  "<name>.jpg.tmp" in /config/ (a reboot during a marker copy) is removed at
  boot (RemoveLeftoverJpgTmpFiles, main.cpp); wlan.ini.tmp is left to the WiFi
  file recovery. RenameFile() across file systems (EXDEV: card <-> settings
  partition) now uses CopyFileReplace() and removes the source only after
  that worked, so source and target are never both lost. Host tests of
  CopyFile / CopyFileReplace / RenameFile and the sweep (POSIX, rename()
  injected to act like FatFS or a cross-mount rename):
  jomjol_helper/test/host.
- The alignment page (readconfigparam.js UpdateConfigReference(s)) no longer
  deletes the marker images in /config/ before copying the new ones over them.
  Per marker it copies "<name>_org.jpg" first and "<name>.jpg" only if that
  worked, and stops at the first failed copy; config.ini is then not saved and
  the page says that the marker images may be partly updated and to save again
  before rebooting.
- Saving config.ini from the pages (SaveConfigToServer / SaveConfigTextToServer
  in readconfigcommon.js: alignment, digits, analog, reference, settings, raw
  editor, setup steps) no longer deletes config.ini first. The upload endpoint
  refuses an existing file, so the text is uploaded to /config/config.ini.new
  (a leftover deleted first) and /editflow?task=copy copies it over config.ini
  (CopyFileReplace, atomic in flash), then config.ini.new is deleted. On any
  failure the device keeps the previous config.ini, the page shows one error
  (the upload's own message is not shown as well) and does not report "saved"
  (nor reboot, in the setup steps). A save cut short (reboot, lost
  connection) can leave /config/config.ini.new or /config/config.ini.tmp in
  the settings partition: harmless (config.ini is either the old or the new
  file, never half written), and the next save removes both (the page deletes
  config.ini.new first, CopyFileReplace removes a leftover config.ini.tmp).
  config.ini.new holds the full config.ini text, so like everything in
  /config/ it is read-sensitive (server_path_read_sensitive: never served to
  a page on another site).
- The reference page (edit_reference.html SaveCanvasToImage) saves the new
  /config/reference.jpg the same way: the image is uploaded to
  /img/tmp/reference.jpg on the card (a leftover deleted first), copied over
  /config/reference.jpg with /editflow?task=copy (img/tmp -> plain
  /config/<name>.jpg is allowed; replaced only once complete), and the staging
  file is deleted. The image is saved before config.ini; if it fails, config.ini
  is not saved either and the page shows an error, not "saved"; if the image
  was saved but config.ini was not, the page says "Reference image saved,
  settings not saved - please save again". Needs a usable card (the staging
  file is on it), like taking the reference image itself.
  Room: until the rename the settings partition (448 KiB) holds reference.jpg
  and reference.jpg.tmp at the same time, so replacing it needs about one more
  image size free. A model install therefore leaves at least 32 KiB plus
  max(5/4 of the size of the current /config/reference.jpg, 96 KiB) free
  (ota_model_reserve_bytes in server_ota.cpp; the current size because the
  image size follows the camera resolution / quality and a new image is about
  as large, 5/4 as a margin for a somewhat larger new image of the same scene,
  and 96 KiB, about a busy VGA JPEG at quality 12, as the floor for a missing
  or small current image), else 507. If the reference image does not fit anyway (e.g. a larger
  image after a resolution change), the copy answers 507 as above, the
  previous reference.jpg and config.ini are kept and the page says that the
  settings partition has no room.
- File server delete (POST /delete/<path>, server_file.cpp delete_post_handler)
  of a file that does not exist answers 404 "File does not exist" (it used to
  answer 200 "File successfully deleted" while logging "File does not exist").
  The pages' FileDeleteOnServer() (readconfigcommon.js) counts 200 and 404 as
  done, but a 404 only when the body says "File does not exist" (a 404 from
  elsewhere, e.g. no /delete handler, is a failure), so the deletes before and
  after a save (config.ini.new in SaveConfigTextToServer, the /img/tmp staging
  file in edit_reference.html SaveCanvasToImage) never break a save; no caller
  uses its result anyway. The handler checks stat() first: ENOENT, ENOTDIR (a
  path component is a file), EINVAL (a name the file system refuses; LittleFS
  also maps errors it does not know to EINVAL) and ENAMETOOLONG answer 404
  "File does not exist", any other stat() error 500 "Failed to delete file"
  with one ERROR log line.
  It then checks unlink(): ENOENT answers 404 "File does not exist", any other
  error 500 "Failed to delete file" with one ERROR log line. Left as is on
  purpose: the file server list's Delete button
  is a plain form post, so for a file that is already gone (another tab, a
  deleted file still listed) the browser shows the plain 404 text page "File
  does not exist"; Back and a reload show the current list (the same for the
  folder answers below).
- File server delete of a folder removes it if it is empty, as stock did
  (stock went through FatFs f_unlink, which removes an empty folder; now
  rmdir(), which also works on the settings LittleFS). The list shows a Delete
  button on folder rows again; a folder with files is emptied first with
  DELETE ALL! inside it. Answers: 303 back to the parent folder's list when
  removed; 404 "File does not exist" if it is already gone; 409 "Folder is not
  empty" for errno ENOTEMPTY (LittleFS: LFS_ERR_NOTEMPTY) or EEXIST (the POSIX
  alternative); 409 "Folder is not empty, in use or read only" for EACCES
  (FatFs maps FR_DENIED for a folder with entries, FR_WRITE_PROTECTED and
  FR_LOCKED for an open folder all to EACCES, so it cannot tell which), each
  with one WARN log line; any other errno 500 "Failed to delete folder" with
  one ERROR log line.
  Never removed, 403 with one ERROR log line and no Delete button in the list
  (server_path_rmdir_refused in server_path.cpp, host-tested): every
  server_path_protected() path (the mount roots /sdcard, /sdcard/ro and
  /sdcard/img, the slot folders /sdcard/log/** and /sdcard/img/** except
  /sdcard/img/tmp, the read-only partition, ambiguous names), plus folders
  the firmware needs that are otherwise writable: /sdcard/config (the
  settings LittleFS mount root), /sdcard/img/tmp itself, /sdcard/firmware
  (/ota staging) and /sdcard/config/certs (MQTT certificates); the last two
  are created at boot only and are often empty (/sdcard/firmware almost
  always), so stock let one click break /ota until the next boot, and
  /sdcard/firmware and /sdcard/img/tmp are also checked at boot by
  SDCardCheckFolderFilePresence. Matching is
  case-insensitive with separators collapsed and trailing dots / spaces
  ignored, like the other path rules. Other empty folders (e.g. one made by
  a ZIP upload, /sdcard/config/<sub>, /sdcard/img/tmp/<sub>) can be removed.
- File server list: names are HTML-escaped. Only a name made of ASCII letters,
  digits and . _ - + = , ; ( ) ! @ $ ~ : (an allowlist,
  server_path_name_safe_for_form in server_path.cpp, host-tested) gets a link
  and a Delete button, with the name as is in the URL. Any other name (any
  other character, for example a space, # ? % & " ' < > ` { } [ ] ^ |, a
  control character or any non-ASCII byte, e.g. UTF-8) is listed as plain
  text with no link and no Delete button: the server does not URL-decode
  paths (get_path_from_uri in server_help.cpp), so a percent-encoded link
  would not find the file. Such a file has to be handled another way (e.g. a
  card file on a computer).
- Known gap (TODO in main.cpp): without the flow, the camera endpoints use the
  built-in camera defaults (VGA, quality 12, LED intensity 4096). The [TakeImage]
  settings are only applied by ClassFlowTakeImage::ReadParameter, which also
  allocates the raw image buffer and may enable demo mode from card files, so
  applying them at boot needs that parsing split out first.
- The status LED never blocks boot: StatusLED() only queues the request for the
  LED task (see above).
- httpd has spare URI handler slots (max_uri_handlers 56, 50 used with the card
  layout's /api/v1/storage, /api/v1/wifi, syslog, /api/v1/log, /api/v1/log/days, /api/v1/images and
  /api/v1/image endpoints) for new endpoints; failed registrations in server_main.cpp (incl. the
  catch-all /*, registered last) are logged.

## Remote syslog: boot replay and send errors (bench, 22 Dec 2026)
Bench finding (build d172c0c, [Syslog] to 10.1.90.1:5514 UDP, RFC 3164 and 5424): after each boot
/api/v1/log/stats showed sent 12, send_errors 28, replayed 3: of the up to 32 lines replayed at
boot only 3 went out.

Cause: the sender sent the whole replay in one burst and counted every failed sendto() as a lost
line. Right after boot the first packet to the syslog host starts an ARP lookup; ESP-IDF's lwIP
(ESP_LWIP_ARP in etharp.c) queues at most ARP_QUEUE_LEN = 3 packets on the pending entry and
answers the rest with ERR_MEM (sendto ENOMEM). So exactly 3 replayed lines were sent and the other
28 dropped (the other 9 sent were, presumably, later live lines). The WiFi driver's 16 static TX buffers give
the same ENOMEM when a burst outruns them (wlanif.c maps ESP_ERR_NO_MEM to ERR_MEM). Not the cause:
the socket is not connect()ed (plain sendto) and lwIP only counts an ICMP port unreachable from the
host's firewall, it never makes a send fail; the sender also waits for an IP address (and up to
60 s for SNTP) before the replay.

Fix (jomjol_syslog/send_retry.h, used by sender_task in syslog.cpp):
- sendto() errors are classified: ENOMEM, ENOBUFS, EAGAIN/EWOULDBLOCK, EINTR, EINPROGRESS,
  EALREADY and lwIP's low-level netif error (errno -1) are transient: the same packet is retried
  after 10, 20, 40, 80, 160, 160 ... ms, for up to 2 s. EHOSTUNREACH, ENETUNREACH, ENETDOWN,
  ENOTCONN, EBADF, ENOTSOCK, EPIPE mean no route / unusable socket. Anything else (ECONNREFUSED,
  should a stack report a closed port, EMSGSIZE, EINVAL, EIO) skips that line only and the replay
  goes on.
- If the retries run out, or there is no route, the sender stalls: it goes offline at that line
  (kept in the RAM ring), closes the socket, drops the wake-ups that lines logged during the retries
  left pending (offline, new lines do not wake it) and so waits about a second before it replays
  from that line (at most the last 32 lines, as at boot). A line that stalls the sender 3 times in
  a row with nothing sent in between is given up (send_errors), so one line cannot stop syslog for
  ever. The count starts afresh when a packet goes out or the [Syslog] config changes.
- "Send stalled (errno N), retrying from line S" is logged (ESP_LOGW) on the first stall of a run
  only, and again after a packet went out (or the config changed): not once a second while the
  network is down. send_stalls counts every stall.
- The per-line decision (sent / stall / give up, and whether to warn) is one pure function,
  decide_line() in send_retry.h, used by sender_task and by the host test of the stall replay.
- Bursts pause 10 ms (pdMS_TO_TICKS(10), at least one tick; one tick at CONFIG_FREERTOS_HZ=100)
  after every 8 packets sent, so a replay or a busy moment does not fill the 16 WiFi TX buffers.
- The rate limit is unchanged: one token per line, taken before the first try (retries take none);
  50 packets/s on average, bursts of 100, lines over it counted as rate_limited and dropped. A line
  replayed after a stall takes a token again, so a long outage can spend its replay on the limit
  (at most 32 lines; well under the burst of 100).
- /api/v1/log/stats: send_errors now counts lines given up; new send_retries (attempts retried after
  a transient error), send_stalls (times the sender stopped and replays later) and socket_errors
  (times socket() failed, e.g. no lwIP socket free: no line is lost, the sender tries again about a
  second later; these used to be counted in send_errors).
- Packets lwIP queues on a pending ARP entry count as sent; if the host never answers ARP they are
  lost without an error (lwIP gives none).
- Host tests (test/host/run_tests.sh): a model of lwIP's 3-packet ARP queue and 16 TX buffers
  reproduces the bench numbers without retries (3 of 32 sent) and shows all 32 replayed lines going
  out once, in order, with them; stalls longer than the retry budget lose no line.

## MQTT at boot
Upstream only calls MQTT_Configure from ClassFlowMQTT (inside the flow), so with
the flow skipped there is no MQTT. Add a boot-time path: read the [MQTT] section of
config.ini (Uri, ClientID, user, password, MainTopic, CACert/ClientCert/ClientKey,
RetainMessages...) with the existing config parser helpers, call MQTT_Configure +
MQTT_Init after WiFi is up, and publish the device status / a "card missing" problem
message on the existing problem/status topics (LWT already exists). When the flow
does run normally, it must not double-configure (flow init stays the owner then,
or reuse the boot config; no duplicate client).
- Implemented in MQTTWithoutFlow.cpp: app_main only creates task_MQTTNoFlow, which
  reads config.ini, starts the client and republishes the state on connect and every
  5 minutes. HA discovery announces the per-number entities from the ROI names, so the
  "Problem" binary sensors exist and turn on. /doinit answers 503 while it runs.
- config.ini (/sdcard/config/config.ini) and the MQTT certificate files are in the
  LittleFS settings partition in flash (merged card layout work), so MQTT also starts
  with no card, as long as the settings partition holds a config.ini.

## Firmware OTA without a card
Upstream /ota stages the upload in /sdcard/firmware then flashes it. Add a
direct-to-flash path as a separate endpoint for scripts, POST /ota_direct: stream
the HTTP POST body (raw firmware.bin) straight into the inactive OTA slot with
esp_ota_begin/esp_ota_write/esp_ota_end, verify, set boot partition, reply, reboot.
/ota is unchanged when the card is present (zip/html update flow); without a card
it answers 503 and points to /ota_direct. Respect basic auth
(APPLY_BASIC_AUTH_FILTER). Reject bodies larger than the slot.
- Usage: curl -H "Content-Type: application/octet-stream" --data-binary @firmware.bin http://<host>/ota_direct
  (Content-Type is required so a browser page on another site cannot post it
  without a CORS preflight; add -u user:pass with basic auth.)
- Basic auth is off by default, so the Host header is checked too (DNS rebinding:
  a page on another site whose name resolves to the camera's IP). Allowed: an IPv4
  address literal (exactly four dotted decimal parts 0-255, no leading zeros: `1.2.3`,
  `0x7f.1` or a trailing space are refused), an IPv6 literal in brackets, the device
  hostname, `hostname.local`, a name listed in config.ini `[System] AllowedHosts`
  (comma / space separated: DDNS or CNAME aliases, `hostname.<your domain>`, a reverse
  proxy that passes its own name on), each optionally with `:port`, or no Host header.
  `hostname.<any other domain>` is refused (an attacker can name a domain like that);
  lwIP keeps no DHCP domain name, so `hostname.<DHCP domain>` must be listed in
  AllowedHosts. Anything else gets 403, whose plain text (nosniff) names the refused Host and says
  to use the IP address (given when known), hostname or hostname.local, or to list the name in
  `[System] AllowedHosts`. Rules: jomjol_wlan/host_check.cpp (host tests in
  jomjol_wlan/test/host). AllowedHosts is read at boot from the settings partition
  (also without a card) and again by every InitFlow(). With basic auth configured, a
  request with valid credentials is never Host-checked (a page on another site cannot
  send them), and one without gets 401. The check runs centrally in
  basic_auth_request_filter() for every request other than GET/HEAD
  (POST /ota_direct, /upload, /delete, ...) and, via
  APPLY_HOST_CHECK_AND_BASIC_AUTH_FILTER, for the GET endpoints that change state:
  /ota, /reboot, /doinit, /setPreValue(.html), /flow_start, /editflow,
  /mqtt_publish_discovery, /GPIO, /lighton, /lightoff, /save. GET /fileserver/ also
  checks it for the settings partition (`/fileserver/config/...`: config.ini with the
  MQTT password and InfluxDB token, certificate keys), and sends those without
  `Access-Control-Allow-Origin: *` (server_path_read_sensitive()). Requests that come
  in over the setup access point are not checked (captive portal).
- Logging until the flow is stopped uses ESP_LOG only (console + syslog), never
  LogFile: a running flow round may hold the LogFile lock on a hanging card, which
  would stall the web server task.
- Checks before anything is stopped (ota_check_image(), shared with the card
  path): image and app descriptor magic, chip id of this target, same
  project_name as the running firmware, and the fork marker: a custom app
  description (.rodata_custom_desc, right after esp_app_desc_t, kept by
  "-u aiote_fork_app_desc") with magic "FORK" and tag "aiote-fork/storage-split/1".
  The project name stays AI-on-the-edge (output file names unchanged), so the
  marker is what tells this fork from stock images. ?force=1 skips the project
  name and marker checks; the card path has no force: /ota checks the uploaded
  image when it stages it (ota_check_staged_image) and answers 409 with the
  reason, deleting it; an image staged some other way is refused and deleted at
  boot (update.txt, logged).
- A running flow is stopped at a safe point (between rounds) and parked; if no
  round ends within 60 s, the flow task is suspended and the device restarts with
  esp_restart() directly afterwards (no SD card, log or camera access). As the
  suspended task may hold a lock that ESP_LOG (stdout) or esp_restart()'s shutdown
  handlers then wait on forever, the RTC watchdog is armed as a hard-reset
  backstop at that point (5 minutes for the update) and again before the restart
  (15 s).
- A flow task already in its final idle loop (autostart off, setup mode) is not
  stopped and does not count as running, so a failed /ota_direct then answers
  without a reboot. On every failure that does not reboot, the OTA LED code is
  switched off again.

## App rollback
CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y (anti-rollback off). The bootloader starts
an OTA-written app (/ota_direct, or /ota via the card and update.txt) in state
pending verify. CheckOTAUpdate (early in app_main, before WiFi and the card-staged
update) starts task_ota_confirm, which polls once a second and marks the app valid
(esp_ota_mark_app_valid_cancel_rollback, up to 5 attempts 500 ms apart, again
after 30 s if all fail) only when all hold:
- the WiFi station interface is up and has an IP address, and
- register_server_ota_sdcard_uri() registered /ota_direct on a running web server,
  and
- the flow start settled: OtaConfirmFlowSettled() was called after the first
  doflow() of task_autodoFlow, when autostart is off (setup mode), or from the
  no-flow paths of app_main (no config.ini; init errors or no card, after
  MQTTStartWithoutFlow), or else 120 s have passed since the task first saw WiFi
  IP + web server up (flow delayed 5 min after a panic, slow or hung round).
If they do not hold by the deadline, 5 minutes after CheckOTAUpdate or 5 minutes
after WiFi + web server were first seen up, whichever is later (so always after
the 120 s fallback; the app never joins WiFi, never starts httpd, app_main
returned early, or the WiFi network is down at that time), the task marks the app
invalid and restarts (RTC watchdog armed as a backstop in case the restart hangs):
the bootloader starts the previous app. A panic or watchdog reset, a power cut or
a brownout while the app is still pending verify also makes the bootloader go back
(it turns pending verify into aborted). If there is no valid previous app, the new
one is kept (marked valid).
- Planned reboots while pending verify: doReboot() and doRebootOTA() first try to
  confirm (ota_try_confirm, same conditions); if that is not possible they log
  that the reboot rolls back. /reboot and /ota?task=update (firmware) answer 503
  with an explanation instead, unless the conditions hold (then they confirm first
  and go on). A mutex serialises the otadata writes of the task and these callers.
- While the running app is pending verify, esp_ota_begin() refuses an update:
  /ota_direct answers 503 before stopping anything, and a card-staged update.txt is
  left in place instead of being consumed (CheckUpdate). After the confirm task
  confirms, it reboots once (doReboot) if update.txt is still there, so the staged
  update is installed instead of waiting for some later reboot; not if the staged
  image is the running app (same ELF SHA-256: the update just installed, whose
  update.txt the boot could not delete; deleted again then) or would be refused
  (ota_staged_update_needs_reboot).
- CheckUpdate checks that update.txt is gone after deleting it; if it is still
  there (failing card), the staged image is not installed (logged once per boot),
  so a card that cannot delete it never makes the camera install the same image
  (about 1.6 MB of flash writes) at every boot.
- After a rollback, the slot the next update writes is the one that failed
  (esp_ota_get_last_invalid_partition). Installing the same version again is
  allowed (only logged): upstream hung in an endless loop there, before WiFi, with
  update.txt already deleted.
- An app flashed over USB with ota_data_initial.bin (otadata all 0xFF) is marked
  valid by the bootloader on its first boot (set_actual_ota_seq writes ota_seq 1,
  state VALID): nothing to confirm, no task is started.
- Rollback is a bootloader feature: it only works once the bootloader of this
  firmware is on the camera, so bootloader.bin must be flashed at 0x1000 during
  the one USB flash (docs/FLASHING.md). The old bootloader ignores the pending
  state: an app OTA'd onto it simply runs (as before), and nothing rolls back.
