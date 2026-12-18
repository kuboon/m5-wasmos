// m5-wasmos ファームウェア（C 側）。ボード初期化と、Rust から呼ばれるハードウェア関数。
//
// - 画面・タッチ: espressif/m5stack_tab5 BSP（LVGL は使わない）
// - Wi-Fi: ESP32-C6 を esp_hosted / esp_wifi_remote 経由で使う。2 つまで保存し、
//          つながる方に自動で接続する（自宅 / テザリングの切り替え）
// - 設定: USB シリアルのコマンド（wifi / private / update / reboot など）。help で一覧
// - アプリ: SPIFFS（パーティション "apps"）に manifest.json と <id>.cwasm を置く
// - 音声: MP3 を HTTP で取りながら minimp3 でデコードし、BSP のスピーカー（ES8388）で鳴らす

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "bsp/display.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "bsp/m5stack_tab5.h"
#include "bsp/touch.h"
#include "esp_codec_dev.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_lcd_touch_st7123.h"
#include "esp_lcd_panel_io.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_spiffs.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "nvs.h"
#include "minimp3.h"
#include "mp3_stream.h"
#include "nvs_flash.h"
#include "wasmos_hw.h"

static const char *TAG = "wasmos";

// ---------------------------------------------------------------------------
// 基本

void wasmos_hw_log(const char *msg, size_t len) { printf("%.*s\n", (int)len, msg); }

uint64_t wasmos_hw_now_ms(void) { return (uint64_t)(esp_timer_get_time() / 1000); }

uint64_t wasmos_hw_wall_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    // 2024 年より前なら未同期とみなす
    if (tv.tv_sec < 1704067200) return 0;
    return (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

void wasmos_hw_delay_ms(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms ? ms : 1)); }

void *wasmos_hw_alloc(size_t size, size_t align) {
    if (align < sizeof(void *)) align = sizeof(void *);
    return heap_caps_aligned_alloc(align, size ? size : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void wasmos_hw_free(void *p) { heap_caps_free(p); }

// ---------------------------------------------------------------------------
// 画面・タッチ

static esp_lcd_panel_handle_t s_panel;
static esp_lcd_touch_handle_t s_touch;

// Tab5 は製造時期で画面とタッチが違う。BSP の bsp_get_board_version()（static で呼べない）と同じ判定
typedef enum { BOARD_UNKNOWN, BOARD_ILI9881C_GT911, BOARD_ST7123, BOARD_ST7121 } board_version_t;

static board_version_t detect_board(void) {
    if (bsp_feature_enable(BSP_FEATURE_TOUCH, true) != ESP_OK) return BOARD_UNKNOWN;
    vTaskDelay(pdMS_TO_TICKS(500));
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (i2c_master_probe(bus, ESP_LCD_TOUCH_IO_I2C_ST7123_ADDRESS, 100) == ESP_OK) {
        esp_lcd_panel_io_handle_t io = NULL;
        esp_lcd_panel_io_i2c_config_t cfg = ESP_LCD_TOUCH_IO_I2C_ST7123_CONFIG();
        uint8_t fw = 0;
        if (esp_lcd_new_panel_io_i2c(bus, &cfg, &io) != ESP_OK) return BOARD_UNKNOWN;
        esp_err_t err = esp_lcd_panel_io_rx_param(io, 0x0000, &fw, sizeof fw);
        esp_lcd_panel_io_del(io);
        if (err != ESP_OK) return BOARD_UNKNOWN;
        return fw == 1 ? BOARD_ST7121 : BOARD_ST7123;
    }
    if (i2c_master_probe(bus, ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP, 100) == ESP_OK) {
        return BOARD_ILI9881C_GT911;
    }
    return BOARD_UNKNOWN;
}

static void display_init(void) {
    ESP_ERROR_CHECK(bsp_i2c_init());
    // LVGL 版の bsp_display_start と同じ順: 画面の電源 → 機種判定 → DSI の速度を選んで初期化
    ESP_ERROR_CHECK(bsp_feature_enable(BSP_FEATURE_LCD, true));
    board_version_t board = detect_board();
    ESP_LOGI(TAG, "board version: %d", board);
    bsp_display_config_t cfg = {
        .dsi_bus = {
            .phy_clk_src = 0,  // ドライバの既定
            // ST7121 の版だけ 965Mbps（BSP の BSP_LCD_ST712X_MIPI_DSI_LANE_BITRATE_MBPS）
            .lane_bit_rate_mbps = board == BOARD_ST7121 ? 965 : BSP_LCD_MIPI_DSI_LANE_BITRATE_MBPS,
        },
    };
    esp_lcd_panel_io_handle_t io = NULL;
    ESP_ERROR_CHECK(bsp_display_new(&cfg, &s_panel, &io));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));
    ESP_ERROR_CHECK(bsp_display_brightness_init());
    wasmos_hw_backlight(true);

    bsp_touch_config_t tcfg = {0};
    if (bsp_touch_new(&tcfg, &s_touch) != ESP_OK) {
        ESP_LOGE(TAG, "touch init failed");
        s_touch = NULL;
    }
}

// バックライトだけを消す・点ける（スリープ）。bsp_display_enter_sleep はタッチも
// 眠らせてしまい、触って起こせなくなるので使わない
#define BRIGHTNESS 80
void wasmos_hw_backlight(bool on) { bsp_display_brightness_set(on ? BRIGHTNESS : 0); }

void wasmos_hw_draw(int x0, int y0, int x1, int y1, const uint16_t *pixels) {
    if (!s_panel) return;
    esp_lcd_panel_draw_bitmap(s_panel, x0, y0, x1, y1, pixels);
}

int wasmos_hw_touch(uint16_t *xs, uint16_t *ys, int max) {
    if (!s_touch) return 0;
    if (esp_lcd_touch_read_data(s_touch) != ESP_OK) return 0;
    uint16_t strength[10];
    uint8_t n = 0;
    if (max > 10) max = 10;
    if (!esp_lcd_touch_get_coordinates(s_touch, xs, ys, strength, &n, (uint8_t)max)) return 0;
    return n;
}

// ---------------------------------------------------------------------------
// 電源（充電と電池）
//
// Tab5 の充電 IC（IP2326）は I/O エキスパンダ 0x44 の P7（CHG_EN、High で充電）で止まる。
// BSP の expander ドライバは初期化でチップをリセットし、全ピンが Hi-Z + プルダウンになる
// ので、何もしないと充電しない。M5Tab5-UserDemo（setChargeEnable(true)）と M5Unified
// （Power_Class の Tab5 初期化）に合わせて、起動時に CHG_EN を High にする。
// P5（nCHG_QC_EN、Low で 1A / High で 0.5A）も両者と同じく Low にする。
//
// 電池の電圧・電流は INA226（0x41、シャント 5mΩ）。充電中は電流が負に出るので符号を反転する

#define CHG_QC_N_PIN IO_EXPANDER_PIN_NUM_5
#define CHG_EN_PIN IO_EXPANDER_PIN_NUM_7
#define INA226_ADDR 0x41

static i2c_master_dev_handle_t s_ina226;

static void power_init(void) {
    esp_io_expander_handle_t ioe = bsp_io_expander1_init();
    esp_err_t err = ESP_FAIL;
    if (ioe) {
        err = esp_io_expander_set_level(ioe, CHG_QC_N_PIN | CHG_EN_PIN, 0);
        err |= esp_io_expander_set_dir(ioe, CHG_QC_N_PIN | CHG_EN_PIN, IO_EXPANDER_OUTPUT);
        err |= esp_io_expander_set_output_mode(ioe, CHG_QC_N_PIN | CHG_EN_PIN,
                                               IO_EXPANDER_OUTPUT_MODE_PUSH_PULL);
        err |= esp_io_expander_set_level(ioe, CHG_EN_PIN, 1);
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "charge enable failed");

    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = INA226_ADDR,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(bsp_i2c_get_handle(), &dev, &s_ina226) != ESP_OK) s_ina226 = NULL;
}

static bool ina226_read(uint8_t reg, uint16_t *out) {
    uint8_t buf[2];
    if (!s_ina226 || i2c_master_transmit_receive(s_ina226, &reg, 1, buf, 2, 50) != ESP_OK) return false;
    *out = (uint16_t)(buf[0] << 8 | buf[1]);
    return true;
}

// 電池電圧 [mV] と電流 [mA]（+ が充電、- が放電）
static bool battery_read(int *mv, int *ma) {
    uint16_t bus, shunt;
    if (!ina226_read(0x02, &bus) || !ina226_read(0x01, &shunt)) return false;
    *mv = bus * 5 / 4;               // 1.25mV/LSB
    *ma = -(int16_t)shunt / 2;       // 2.5uV/LSB ÷ 5mΩ = 0.5mA/LSB
    return true;
}

int wasmos_hw_battery(int *mv, int *ma) { return battery_read(mv, ma) ? 1 : 0; }

static void power_report(void) {
    int mv, ma;
    bool chg_en = false;
    esp_io_expander_handle_t ioe = bsp_io_expander1_init();
    uint32_t levels = 0;
    if (ioe && esp_io_expander_get_level(ioe, CHG_EN_PIN, &levels) == ESP_OK) chg_en = levels != 0;
    if (!battery_read(&mv, &ma)) {
        printf("power: CHG_EN=%d, battery: read failed\n", chg_en);
        return;
    }
    const char *state = ma > 10 ? "charging" : ma < -10 ? "discharging" : "idle";
    printf("power: CHG_EN=%d, battery %d.%03dV %dmA (%s)\n", chg_en, mv / 1000, mv % 1000, ma, state);
}

// ---------------------------------------------------------------------------
// 保存領域

#define APPS_DIR "/apps"

static void storage_init(void) {
    esp_vfs_spiffs_conf_t conf = {
        .base_path = APPS_DIR,
        .partition_label = "apps",
        .max_files = 4,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) ESP_LOGE(TAG, "spiffs: %s", esp_err_to_name(err));
}

int wasmos_hw_file_read(const char *name, uint8_t **buf, size_t *len) {
    char path[64];
    snprintf(path, sizeof path, APPS_DIR "/%s", name);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = wasmos_hw_alloc(size > 0 ? size : 1, 16);
    if (!p) {
        fclose(f);
        return -2;
    }
    size_t got = fread(p, 1, size, f);
    fclose(f);
    if ((long)got != size) {
        wasmos_hw_free(p);
        return -3;
    }
    *buf = p;
    *len = got;
    return 0;
}

int wasmos_hw_file_write(const char *name, const uint8_t *buf, size_t len) {
    char path[64], tmp[64];
    snprintf(path, sizeof path, APPS_DIR "/%s", name);
    snprintf(tmp, sizeof tmp, APPS_DIR "/%s.t", name);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    size_t put = fwrite(buf, 1, len, f);
    fclose(f);
    if (put != len) {
        remove(tmp);
        return -2;
    }
    remove(path);
    return rename(tmp, path) == 0 ? 0 : -3;
}

// ---------------------------------------------------------------------------
// Wi-Fi（2 スロット）

#define WIFI_SLOTS 2
#define CONNECTED_BIT BIT0
#define FAIL_BIT BIT1

static EventGroupHandle_t s_wifi_events;
static char s_net_status[96] = "Wi-Fi 未設定";
static volatile bool s_connected;
static volatile bool s_update_requested;

typedef struct {
    char ssid[33];
    char pass[65];
} wifi_slot_t;

static bool slot_load(int i, wifi_slot_t *out) {
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) != ESP_OK) return false;
    char key[8];
    size_t n = sizeof out->ssid;
    snprintf(key, sizeof key, "ssid%d", i);
    bool ok = nvs_get_str(h, key, out->ssid, &n) == ESP_OK && out->ssid[0];
    n = sizeof out->pass;
    snprintf(key, sizeof key, "pass%d", i);
    if (nvs_get_str(h, key, out->pass, &n) != ESP_OK) out->pass[0] = 0;
    nvs_close(h);
    return ok;
}

static void slot_save(int i, const char *ssid, const char *pass) {
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return;
    char key[8];
    snprintf(key, sizeof key, "ssid%d", i);
    nvs_set_str(h, key, ssid);
    snprintf(key, sizeof key, "pass%d", i);
    nvs_set_str(h, key, pass);
    nvs_commit(h);
    nvs_close(h);
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        xEventGroupSetBits(s_wifi_events, FAIL_BIT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        wifi_config_t cfg;
        esp_wifi_get_config(WIFI_IF_STA, &cfg);
        snprintf(s_net_status, sizeof s_net_status, "%s  " IPSTR, (char *)cfg.sta.ssid, IP2STR(&e->ip_info.ip));
        s_connected = true;
        xEventGroupSetBits(s_wifi_events, CONNECTED_BIT);
    }
}

// 保存済みのネットワークを順に試し、切れたらまた順に試す
static void wifi_task(void *arg) {
    for (;;) {
        if (s_connected) {
            xEventGroupWaitBits(s_wifi_events, FAIL_BIT, pdTRUE, pdFALSE, portMAX_DELAY);
            continue;
        }
        bool any = false;
        for (int i = 0; i < WIFI_SLOTS && !s_connected; i++) {
            wifi_slot_t slot;
            if (!slot_load(i, &slot)) continue;
            any = true;
            snprintf(s_net_status, sizeof s_net_status, "%s に接続中…", slot.ssid);
            wifi_config_t cfg = {0};
            strlcpy((char *)cfg.sta.ssid, slot.ssid, sizeof cfg.sta.ssid);
            strlcpy((char *)cfg.sta.password, slot.pass, sizeof cfg.sta.password);
            esp_wifi_disconnect();
            esp_wifi_set_config(WIFI_IF_STA, &cfg);
            xEventGroupClearBits(s_wifi_events, CONNECTED_BIT | FAIL_BIT);
            esp_wifi_connect();
            EventBits_t bits = xEventGroupWaitBits(s_wifi_events, CONNECTED_BIT | FAIL_BIT, pdTRUE,
                                                   pdFALSE, pdMS_TO_TICKS(15000));
            if (!(bits & CONNECTED_BIT)) {
                ESP_LOGW(TAG, "wifi: %s failed", slot.ssid);
                xEventGroupClearBits(s_wifi_events, FAIL_BIT);
            }
        }
        if (!any) snprintf(s_net_status, sizeof s_net_status, "Wi-Fi 未設定（USB から wifi コマンドで登録）");
        if (!s_connected) vTaskDelay(pdMS_TO_TICKS(any ? 3000 : 1000));
    }
}

static void wifi_init(void) {
    // ESP32-C6 の電源は I/O エキスパンダの WIFI_EN。入れないと SDIO の初期化がタイムアウトする
    ESP_ERROR_CHECK(bsp_feature_enable(BSP_FEATURE_WIFI, true));
    vTaskDelay(pdMS_TO_TICKS(100));
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp);

    xTaskCreate(wifi_task, "wifi", 4096, NULL, 5, NULL);
}

int wasmos_hw_net_status(char *buf, size_t cap) {
    strlcpy(buf, s_net_status, cap);
    return s_connected ? 1 : 0;
}

bool wasmos_hw_take_update_request(void) {
    bool r = s_update_requested;
    s_update_requested = false;
    return r;
}

// ---------------------------------------------------------------------------
// HTTP（1 本のワーカータスクで順に処理）

#define HTTP_SLOTS 8

typedef enum { H_FREE, H_QUEUED, H_RUNNING, H_DONE, H_ERROR } http_state_t;

typedef struct {
    volatile http_state_t state;
    volatile bool cancelled;
    char *method, *url, *headers;
    uint8_t *req_body;
    size_t req_len;
    int status;
    uint8_t *body;
    size_t len, cap;
    char err[96];
} http_job_t;

static http_job_t s_jobs[HTTP_SLOTS];
static QueueHandle_t s_http_queue;

static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (p) memcpy(p, s, n);
    return p;
}

static void job_clear(http_job_t *j) {
    heap_caps_free(j->method);
    heap_caps_free(j->url);
    heap_caps_free(j->headers);
    heap_caps_free(j->req_body);
    heap_caps_free(j->body);
    memset(j, 0, sizeof *j);
}

static esp_err_t on_http_event(esp_http_client_event_t *e) {
    http_job_t *j = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && e->data_len > 0) {
        if (j->len + e->data_len > j->cap) {
            size_t cap = j->cap ? j->cap * 2 : 16384;
            while (cap < j->len + e->data_len) cap *= 2;
            uint8_t *p = heap_caps_realloc(j->body, cap, MALLOC_CAP_SPIRAM);
            if (!p) return ESP_ERR_NO_MEM;
            j->body = p;
            j->cap = cap;
        }
        memcpy(j->body + j->len, e->data, e->data_len);
        j->len += e->data_len;
    }
    return ESP_OK;
}

static esp_http_client_method_t method_of(const char *m) {
    if (!strcmp(m, "POST")) return HTTP_METHOD_POST;
    if (!strcmp(m, "PUT")) return HTTP_METHOD_PUT;
    if (!strcmp(m, "DELETE")) return HTTP_METHOD_DELETE;
    if (!strcmp(m, "PATCH")) return HTTP_METHOD_PATCH;
    if (!strcmp(m, "HEAD")) return HTTP_METHOD_HEAD;
    if (!strcmp(m, "OPTIONS")) return HTTP_METHOD_OPTIONS;
    return HTTP_METHOD_GET;
}

static void http_task(void *arg) {
    for (;;) {
        int idx;
        xQueueReceive(s_http_queue, &idx, portMAX_DELAY);
        http_job_t *j = &s_jobs[idx];
        if (j->cancelled) {
            job_clear(j);
            continue;
        }
        j->state = H_RUNNING;
        esp_http_client_config_t cfg = {
            .url = j->url,
            .method = method_of(j->method),
            .event_handler = on_http_event,
            .user_data = j,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = 20000,
            .buffer_size = 4096,
            .max_redirection_count = 5,
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        // "name: value\r\n" を分解してヘッダに入れる
        for (char *line = j->headers; line && *line;) {
            char *end = strstr(line, "\r\n");
            if (end) *end = 0;
            char *colon = strchr(line, ':');
            if (colon) {
                *colon = 0;
                const char *v = colon + 1;
                while (*v == ' ') v++;
                esp_http_client_set_header(c, line, v);
            }
            line = end ? end + 2 : NULL;
        }
        if (j->req_len) esp_http_client_set_post_field(c, (const char *)j->req_body, j->req_len);
        esp_err_t err = esp_http_client_perform(c);
        if (err == ESP_OK) {
            j->status = esp_http_client_get_status_code(c);
            j->state = H_DONE;
        } else {
            snprintf(j->err, sizeof j->err, "%s", esp_err_to_name(err));
            j->state = H_ERROR;
        }
        esp_http_client_cleanup(c);
        if (j->cancelled) job_clear(j);
    }
}

uint32_t wasmos_hw_http_start(const char *method, const char *url, const char *headers,
                              const uint8_t *body, size_t body_len) {
    for (int i = 0; i < HTTP_SLOTS; i++) {
        http_job_t *j = &s_jobs[i];
        if (j->state != H_FREE) continue;
        memset(j, 0, sizeof *j);
        j->method = dup_str(method);
        j->url = dup_str(url);
        j->headers = dup_str(headers);
        if (body_len) {
            j->req_body = heap_caps_malloc(body_len, MALLOC_CAP_SPIRAM);
            memcpy(j->req_body, body, body_len);
            j->req_len = body_len;
        }
        j->state = H_QUEUED;
        xQueueSend(s_http_queue, &i, portMAX_DELAY);
        return (uint32_t)i + 1;
    }
    return 0;  // 空きなし（Rust 側は失敗として扱う）
}

int wasmos_hw_http_poll(uint32_t handle, int *status, const uint8_t **body, size_t *len,
                        const char **err) {
    if (handle == 0 || handle > HTTP_SLOTS) {
        *err = "no free http slot";
        return 2;
    }
    http_job_t *j = &s_jobs[handle - 1];
    switch (j->state) {
        case H_DONE:
            *status = j->status;
            *body = j->body;
            *len = j->len;
            return 1;
        case H_ERROR:
            *err = j->err;
            return 2;
        default:
            return 0;
    }
}

void wasmos_hw_http_free(uint32_t handle) {
    if (handle == 0 || handle > HTTP_SLOTS) return;
    http_job_t *j = &s_jobs[handle - 1];
    if (j->state == H_DONE || j->state == H_ERROR) {
        job_clear(j);
    } else if (j->state != H_FREE) {
        j->cancelled = true;  // ワーカーが終わったら片付ける
    }
}

// ---------------------------------------------------------------------------
// 音声（MP3 を url から取得しながら再生する。同時に 1 本だけ）
//
// スピーカーは BSP の bsp_audio_codec_speaker_init()（ES8388 + I2S、アンプは I/O エキスパンダの
// SPK_EN）。取得とデコードは audio タスクが行い、メインループ（Rust）は待たない。
// HTTP は esp_http_client を open / read で使う（http_task は応答を全部溜めるので使わない）。
//
// デコード済み PCM は PSRAM のリングバッファ（数秒分）に溜め、書き込み専用タスクが
// スピーカーへ流す。取得・デコードと書き込みを同じタスクで直列にやると、HTTP 読み取りが
// 詰まったあいだ I2S の DMA バッファ（数十 ms）が空になって音がプツプツ切れるため。
// 再生中は Wi-Fi の省電力も切る（読み取り遅延のスパイクを減らす）。
//
// play / stop のたびに s_audio_gen を増やし、audio タスクは自分の世代が古くなったら黙って止める。
// リングの中身も世代で持ち、古い世代の音は writer が捨てて鳴らさない。
// 終わり（自然終了・失敗）は世代が今のままのときだけ s_audio_ended に置く。なので stop と、
// 次の play で置き換えたぶんの終わりは返らない。自然終了はリングを鳴らし切ってから終わりにする。
//
// Tab5 のスピーカーは 1 つなので、ステレオは左右を混ぜ、いつも 2ch（同じ音）で出す

#define AUDIO_HTTP_TIMEOUT_MS 10000
#define AUDIO_MAX_REDIRECTS 5
// リングバッファの容量（2ch 1 フレーム単位）。48kHz で 4 秒ぶん。低いレートではその分長く持つ
#define AUDIO_RING_FRAMES (48000 * 4)
// writer が 1 回にスピーカーへ書くフレーム数。stop 後に漏れる古い音はこの長さまで（48kHz で約 11ms）
#define AUDIO_WRITE_FRAMES 512

static esp_codec_dev_handle_t s_spk;
static SemaphoreHandle_t s_audio_lock;
static TaskHandle_t s_audio_task;
static TaskHandle_t s_audio_writer;
static void *s_audio_work;     // mp3_stream のデコーダとバッファ
static int16_t *s_audio_tmp;   // デコード結果を 2ch に直す作業用（audio タスク）
static int16_t *s_audio_out;   // リングから取り出してスピーカーへ書く分（writer タスク）
static char *s_audio_url;      // 次に鳴らす url（audio タスクが取る）
static volatile uint32_t s_audio_gen;
static int s_audio_ended;      // 0: なし / 1: 最後まで / 2: 失敗
static char s_audio_err[96];
static volatile int s_audio_volume = 60;

// PCM リングバッファ。s_ring_lock で守る。満杯・空の待ちは二値セマフォで知らせる
// （取りこぼしても 20ms のタイムアウトで見直すので、通知は「変わったかも」でよい）
static int16_t *s_ring;  // AUDIO_RING_FRAMES * 2ch
static SemaphoreHandle_t s_ring_lock;
static SemaphoreHandle_t s_ring_data;   // リングにデータが入った・状態が変わった
static SemaphoreHandle_t s_ring_space;  // リングに空きができた・状態が変わった
static SemaphoreHandle_t s_ring_done;   // writer がその世代の後始末を終えた
static size_t s_ring_head, s_ring_tail, s_ring_count;  // フレーム単位
static uint32_t s_ring_gen;   // リングに入っている音の世代（0: なし）
static int s_ring_hz;         // リングに入っている音のサンプルレート
static bool s_ring_eof;       // producer が最後まで入れた（鳴らし切ったら終わり）
static bool s_ring_discard;   // 失敗したので残りを鳴らさず捨てる
static bool s_ring_codec_err; // writer 側でコーデックが開けなかった・書けなかった
static uint32_t s_writer_gen; // writer が今扱っている世代（0: 待機中）

typedef struct {
    uint32_t gen;
    esp_http_client_handle_t http;
    int64_t length, got;  // length は Content-Length（分からなければ 0）
    int hz;
} audio_ctx_t;

static bool audio_cancelled(void *ctx) { return ((audio_ctx_t *)ctx)->gen != s_audio_gen; }

static int audio_read(void *ctx, uint8_t *buf, int cap, char *err, size_t err_cap) {
    audio_ctx_t *a = ctx;
    int r = esp_http_client_read(a->http, (char *)buf, cap);
    if (r < 0) {
        snprintf(err, err_cap, "read failed");
        return -1;
    }
    if (r == 0 && a->length > 0 && a->got < a->length) {
        snprintf(err, err_cap, "connection closed");
        return -1;
    }
    a->got += r;
    return r;
}

// デコード結果（1ch/2ch）を 2ch に直してリングへ入れる。満杯なら空くまで待つ
static int audio_write(void *ctx, const int16_t *pcm, int samples, int channels, int hz, char *err,
                       size_t err_cap) {
    audio_ctx_t *a = ctx;
    for (int i = 0; i < samples; i++) {
        int16_t v = channels == 2 ? (int16_t)(((int)pcm[2 * i] + pcm[2 * i + 1]) / 2) : pcm[i];
        s_audio_tmp[2 * i] = v;
        s_audio_tmp[2 * i + 1] = v;
    }
    int done = 0;
    while (done < samples) {
        xSemaphoreTake(s_ring_lock, portMAX_DELAY);
        if (a->gen != s_audio_gen || s_ring_gen != a->gen) {
            xSemaphoreGive(s_ring_lock);
            snprintf(err, err_cap, "cancelled");
            return -1;
        }
        if (s_ring_codec_err) {
            xSemaphoreGive(s_ring_lock);
            snprintf(err, err_cap, "codec write failed");
            return -1;
        }
        if (s_ring_hz != 0 && s_ring_hz != hz && s_ring_count > 0) {
            // サンプルレートが変わる。古いレートの分を鳴らし切ってから入れる
            xSemaphoreGive(s_ring_lock);
            xSemaphoreTake(s_ring_space, pdMS_TO_TICKS(20));
            continue;
        }
        s_ring_hz = hz;
        size_t free_frames = AUDIO_RING_FRAMES - s_ring_count;
        size_t n = (size_t)(samples - done) < free_frames ? (size_t)(samples - done) : free_frames;
        if (n > 0) {
            size_t first = AUDIO_RING_FRAMES - s_ring_tail;
            if (first > n) first = n;
            memcpy(s_ring + s_ring_tail * 2, s_audio_tmp + done * 2, first * 2 * sizeof(int16_t));
            if (n > first) {
                memcpy(s_ring, s_audio_tmp + (done + (int)first) * 2,
                       (n - first) * 2 * sizeof(int16_t));
            }
            s_ring_tail = (s_ring_tail + n) % AUDIO_RING_FRAMES;
            s_ring_count += n;
            done += (int)n;
        }
        xSemaphoreGive(s_ring_lock);
        xSemaphoreGive(s_ring_data);
        if (done < samples) xSemaphoreTake(s_ring_space, pdMS_TO_TICKS(20));
    }
    return 0;
}

// url を開いて 200 の本文まで進める（リダイレクトは esp_https_ota と同じ手順で追う）
static bool audio_open(audio_ctx_t *a, const char *url, char *err, size_t err_cap) {
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = AUDIO_HTTP_TIMEOUT_MS,
        .buffer_size = 4096,
        .max_redirection_count = AUDIO_MAX_REDIRECTS,
    };
    a->http = esp_http_client_init(&cfg);
    if (!a->http) {
        snprintf(err, err_cap, "bad url");
        return false;
    }
    for (int i = 0; i <= AUDIO_MAX_REDIRECTS; i++) {
        esp_err_t e = esp_http_client_open(a->http, 0);
        if (e != ESP_OK) {
            snprintf(err, err_cap, "%s", esp_err_to_name(e));
            return false;
        }
        a->length = esp_http_client_fetch_headers(a->http);
        if (a->length < 0) {
            snprintf(err, err_cap, "no response");
            return false;
        }
        int status = esp_http_client_get_status_code(a->http);
        if (status == 200) return true;
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            if (esp_http_client_set_redirection(a->http) != ESP_OK) break;
            esp_http_client_flush_response(a->http, NULL);
            continue;
        }
        snprintf(err, err_cap, "HTTP %d", status);
        return false;
    }
    snprintf(err, err_cap, "too many redirects");
    return false;
}

// リングから取り出してスピーカーへ流す。コーデックの開閉と音量はここだけで触る
static void audio_writer_task(void *arg) {
    bool open = false;
    int hz = 0, volume = -1;
    for (;;) {
        xSemaphoreTake(s_ring_data, pdMS_TO_TICKS(100));

        xSemaphoreTake(s_ring_lock, portMAX_DELAY);
        uint32_t gen = s_ring_gen;
        bool stale = gen != 0 && (gen != s_audio_gen || s_ring_discard || s_ring_codec_err);
        bool drained = gen != 0 && s_ring_count == 0 && s_ring_eof;
        size_t n = 0;
        int ring_hz = s_ring_hz;
        if (gen != 0 && !stale && s_ring_count > 0) {
            n = s_ring_count < AUDIO_WRITE_FRAMES ? s_ring_count : AUDIO_WRITE_FRAMES;
            size_t first = AUDIO_RING_FRAMES - s_ring_head;
            if (first > n) first = n;
            memcpy(s_audio_out, s_ring + s_ring_head * 2, first * 2 * sizeof(int16_t));
            if (n > first) {
                memcpy(s_audio_out + first * 2, s_ring, (n - first) * 2 * sizeof(int16_t));
            }
            s_ring_head = (s_ring_head + n) % AUDIO_RING_FRAMES;
            s_ring_count -= n;
            s_writer_gen = gen;
        }
        if (stale || drained) {
            // 世代の後始末。古い音は捨て、鳴らし切った分はここで終わり
            s_ring_head = s_ring_tail = s_ring_count = 0;
            s_ring_gen = 0;
            s_ring_hz = 0;
            s_ring_eof = false;
            s_ring_discard = false;
            s_writer_gen = 0;
        }
        xSemaphoreGive(s_ring_lock);
        xSemaphoreGive(s_ring_space);

        if (stale || drained) {
            if (open) {
                esp_codec_dev_close(s_spk);
                open = false;
                hz = 0;
                volume = -1;
            }
            xSemaphoreGive(s_ring_done);
            continue;
        }
        if (n == 0) continue;

        if (!open || hz != ring_hz) {
            if (open) esp_codec_dev_close(s_spk);
            esp_codec_dev_sample_info_t fs = {
                .bits_per_sample = 16,
                .channel = 2,
                .sample_rate = (uint32_t)ring_hz,
            };
            open = esp_codec_dev_open(s_spk, &fs) == ESP_CODEC_DEV_OK;
            if (!open) {
                ESP_LOGW(TAG, "audio: codec open failed (%d Hz)", ring_hz);
                xSemaphoreTake(s_ring_lock, portMAX_DELAY);
                s_ring_codec_err = true;
                xSemaphoreGive(s_ring_lock);
                xSemaphoreGive(s_ring_data);
                continue;
            }
            hz = ring_hz;
            volume = -1;
        }
        int vol = s_audio_volume;
        if (vol != volume) {
            esp_codec_dev_set_out_vol(s_spk, vol);
            esp_codec_dev_set_out_mute(s_spk, vol == 0);
            volume = vol;
        }
        if (esp_codec_dev_write(s_spk, s_audio_out, (int)n * 2 * (int)sizeof(int16_t)) !=
            ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "audio: codec write failed");
            xSemaphoreTake(s_ring_lock, portMAX_DELAY);
            s_ring_codec_err = true;
            xSemaphoreGive(s_ring_lock);
            xSemaphoreGive(s_ring_data);
        }
        // まだ残っていれば待たずに次へ
        xSemaphoreGive(s_ring_data);
    }
}

static mp3_stream_result_t audio_play_url(audio_ctx_t *a, const char *url, char *err, size_t err_cap) {
    // 前の世代の後始末（writer の捨て・閉じ）が終わるまで待ってからリングを自分の世代にする。
    // これで stop・差し替えのあとに古い音が漏れない
    for (;;) {
        xSemaphoreTake(s_ring_lock, portMAX_DELAY);
        bool busy = s_writer_gen != 0 && s_writer_gen != a->gen;
        bool leftover = s_ring_gen != 0 && s_ring_gen != a->gen;
        xSemaphoreGive(s_ring_lock);
        if (!busy && !leftover) break;
        if (audio_cancelled(a)) return MP3_STREAM_CANCELLED;
        xSemaphoreGive(s_ring_data);
        xSemaphoreTake(s_ring_done, pdMS_TO_TICKS(20));
    }
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    s_ring_head = s_ring_tail = s_ring_count = 0;
    s_ring_gen = a->gen;
    s_ring_hz = 0;
    s_ring_eof = false;
    s_ring_discard = false;
    s_ring_codec_err = false;
    xSemaphoreGive(s_ring_lock);

    // 再生中は Wi-Fi 省電力を切る。終わったら元の設定に戻す
    wifi_ps_type_t ps_prev = WIFI_PS_MIN_MODEM;
    esp_wifi_get_ps(&ps_prev);
    esp_wifi_set_ps(WIFI_PS_NONE);

    mp3_stream_result_t r = MP3_STREAM_ERROR;
    if (audio_open(a, url, err, err_cap)) {
        mp3_stream_io_t io = {
            .ctx = a,
            .read = audio_read,
            .write = audio_write,
            .cancelled = audio_cancelled,
        };
        r = mp3_stream_play(&io, s_audio_work, err, err_cap);
    }
    if (a->http) {
        esp_http_client_close(a->http);
        esp_http_client_cleanup(a->http);
        a->http = NULL;
    }
    // 失敗でも、そのあいだに stop・play されていたら止められた扱い
    if (r == MP3_STREAM_ERROR && audio_cancelled(a)) r = MP3_STREAM_CANCELLED;

    // writer に終わりを伝える。自然終了は鳴らし切り、失敗・キャンセルは残りを捨てる
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    if (s_ring_gen == a->gen) {
        if (r == MP3_STREAM_OK) {
            s_ring_eof = true;
        } else {
            s_ring_discard = true;
        }
    }
    xSemaphoreGive(s_ring_lock);
    xSemaphoreGive(s_ring_data);

    // writer の後始末（鳴らし切り・コーデック閉じ）が済むまで待つ。
    // 途中で stop・次の play が来たら、後始末は writer と次の世代に任せて抜ける
    for (;;) {
        xSemaphoreTake(s_ring_lock, portMAX_DELAY);
        bool mine = s_ring_gen == a->gen;
        xSemaphoreGive(s_ring_lock);
        if (!mine) break;
        if (audio_cancelled(a)) {
            if (r == MP3_STREAM_OK) r = MP3_STREAM_CANCELLED;
            break;
        }
        xSemaphoreTake(s_ring_done, pdMS_TO_TICKS(20));
    }

    esp_wifi_set_ps(ps_prev);
    return r;
}

static void audio_task(void *arg) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            xSemaphoreTake(s_audio_lock, portMAX_DELAY);
            char *url = s_audio_url;
            s_audio_url = NULL;
            uint32_t gen = s_audio_gen;
            xSemaphoreGive(s_audio_lock);
            if (!url) break;

            audio_ctx_t a = {.gen = gen};
            char err[sizeof s_audio_err] = "";
            mp3_stream_result_t r = audio_play_url(&a, url, err, sizeof err);
            if (r == MP3_STREAM_ERROR) ESP_LOGW(TAG, "audio: %s: %s", url, err);
            heap_caps_free(url);

            xSemaphoreTake(s_audio_lock, portMAX_DELAY);
            if (r != MP3_STREAM_CANCELLED && gen == s_audio_gen) {
                s_audio_ended = r == MP3_STREAM_OK ? 1 : 2;
                strlcpy(s_audio_err, err, sizeof s_audio_err);
            }
            xSemaphoreGive(s_audio_lock);
        }
    }
}

static void audio_init(void) {
    s_spk = bsp_audio_codec_speaker_init();
    s_audio_lock = xSemaphoreCreateMutex();
    s_ring_lock = xSemaphoreCreateMutex();
    s_ring_data = xSemaphoreCreateBinary();
    s_ring_space = xSemaphoreCreateBinary();
    s_ring_done = xSemaphoreCreateBinary();
    s_audio_work = heap_caps_aligned_alloc(16, mp3_stream_work_size(), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_audio_tmp = heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_audio_out = heap_caps_malloc(AUDIO_WRITE_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_ring = heap_caps_malloc((size_t)AUDIO_RING_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!s_spk || !s_audio_lock || !s_ring_lock || !s_ring_data || !s_ring_space || !s_ring_done ||
        !s_audio_work || !s_audio_tmp || !s_audio_out || !s_ring) {
        ESP_LOGE(TAG, "audio init failed");
        s_spk = NULL;
        return;
    }
    // minimp3 はデコードのたびにスタックに十数 KB 使う。TLS（https）のぶんも見て大きめに PSRAM へ
    if (xTaskCreatePinnedToCoreWithCaps(audio_task, "audio", 64 * 1024, NULL, 6, &s_audio_task, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "audio task failed");
        s_audio_task = NULL;
        return;
    }
    // 書き込みは取得・デコードに邪魔されないよう別コアで。優先度は audio と同じ
    if (xTaskCreatePinnedToCoreWithCaps(audio_writer_task, "audio_out", 16 * 1024, NULL, 6,
                                        &s_audio_writer, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "audio writer task failed");
        s_audio_writer = NULL;
    }
}

int wasmos_hw_audio_play(const char *url) {
    if (!s_spk || !s_audio_task || !s_audio_writer) return -1;
    char *u = dup_str(url);
    if (!u) return -2;
    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    heap_caps_free(s_audio_url);
    s_audio_url = u;
    s_audio_gen++;
    s_audio_ended = 0;
    xSemaphoreGive(s_audio_lock);
    // writer にも知らせて、古い世代の残りをすぐ捨てさせる
    xSemaphoreGive(s_ring_data);
    xTaskNotifyGive(s_audio_task);
    return 0;
}

void wasmos_hw_audio_stop(void) {
    if (!s_audio_lock) return;
    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    heap_caps_free(s_audio_url);
    s_audio_url = NULL;
    s_audio_gen++;
    s_audio_ended = 0;
    xSemaphoreGive(s_audio_lock);
    if (s_ring_data) xSemaphoreGive(s_ring_data);
}

void wasmos_hw_audio_set_volume(int percent) {
    s_audio_volume = percent < 0 ? 0 : percent > 100 ? 100 : percent;
}

int wasmos_hw_audio_take_ended(char *err, size_t cap) {
    if (!s_audio_lock) return 0;
    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    int r = s_audio_ended;
    if (r == 2) strlcpy(err, s_audio_err, cap);
    s_audio_ended = 0;
    xSemaphoreGive(s_audio_lock);
    return r;
}

// ---------------------------------------------------------------------------
// USB シリアルのコマンド（1 行 1 コマンド。区切りは空白、行にタブがあればタブ）
//
//   wifi                     保存済み一覧
//   wifi <0|1> <ssid> [pass] 保存（0: 自宅, 1: テザリング など。0 を先に試す）
//   wifi <0|1> clear         消去
//   private                  非公開ソースの設定を表示
//   private <base-url> [min] 非公開ソースの base URL（と UTC からの時差・分）を保存
//   private clear            非公開ソースを消去（時差はそのまま）
//   update                   アプリを更新
//   power                    充電の設定と電池の電圧・電流
//   reboot
//
// SSID に空白がある（"xxx の iPhone" など）ときはタブ区切りで送る。サイトの書き込みページはそうする
//
// private はランチャーの storage（`<app>~<key>` のファイル。firmware/esp/rust/src/platform.rs の
// storage_file）に直接書く。ランチャーは確認のたびに storage から読み直すので、次の確認から効く
// （manifest の取り直しは数分おきなので、すぐ試すならランチャーを開き直す）。1 行は 200 バイトまで。Rust 側の storage_set はメモリに溜めて flush_storage で書くが、ランチャーは
// この 2 つのキーを storage_set しないので上書きされることはない。SPIFFS の VFS はロックを
// 持つので、Rust のタスクがほかのファイルを書いている最中でも壊れない。
// 非公開ソースのアプリを本体に入れるのは update（firmware/esp/rust/src/update.rs が同じファイルを読む）

#define PRIVATE_BASE_FILE "launcher~private_base"
#define PRIVATE_OFFSET_FILE "launcher~utc_offset"

// storage のファイルを文字列で表示する（無い・空なら "(none)"）
static void print_storage_str(const char *label, const char *name) {
    uint8_t *buf = NULL;
    size_t len = 0;
    if (wasmos_hw_file_read(name, &buf, &len) == 0 && len > 0) {
        printf("%s: %.*s\n", label, (int)len, (const char *)buf);
    } else {
        printf("%s: (none)\n", label);
    }
    if (buf) wasmos_hw_free(buf);
}

static int write_storage_str(const char *name, const char *value) {
    return wasmos_hw_file_write(name, (const uint8_t *)value, strlen(value));
}

static void console_init(void) {
    // stdin をブロッキングで読めるように USB Serial/JTAG のドライバを入れる
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) usb_serial_jtag_vfs_use_driver();
    setvbuf(stdin, NULL, _IONBF, 0);
}

static void console_task(void *arg) {
    char line[200];
    for (;;) {
        if (!fgets(line, sizeof line, stdin)) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        line[strcspn(line, "\r\n")] = 0;
        char *argv[4] = {0};
        int argc = 0;
        const char *sep = strchr(line, '\t') ? "\t" : " ";
        for (char *t = strtok(line, sep); t && argc < 4; t = strtok(NULL, sep)) argv[argc++] = t;
        if (argc == 0) continue;
        if (!strcmp(argv[0], "wifi")) {
            if (argc == 1) {
                for (int i = 0; i < WIFI_SLOTS; i++) {
                    wifi_slot_t s;
                    printf("wifi %d: %s\n", i, slot_load(i, &s) ? s.ssid : "(none)");
                }
                printf("status: %s\n", s_net_status);
            } else if (argc >= 3 && (argv[1][0] == '0' || argv[1][0] == '1')) {
                int i = argv[1][0] - '0';
                if (!strcmp(argv[2], "clear")) {
                    slot_save(i, "", "");
                    printf("wifi %d cleared\n", i);
                } else {
                    slot_save(i, argv[2], argc > 3 ? argv[3] : "");
                    printf("wifi %d saved: %s\n", i, argv[2]);
                }
                esp_wifi_disconnect();  // 新しい設定で接続し直す
            } else {
                printf("usage: wifi <0|1> <ssid> [password] | wifi <0|1> clear\n");
            }
        } else if (!strcmp(argv[0], "private")) {
            if (argc == 1) {
                print_storage_str("private base", PRIVATE_BASE_FILE);
                print_storage_str("utc offset (min)", PRIVATE_OFFSET_FILE);
            } else if (!strcmp(argv[1], "clear")) {
                if (write_storage_str(PRIVATE_BASE_FILE, "") == 0) {
                    printf("private cleared\n");
                } else {
                    printf("private: write failed\n");
                }
            } else {
                // 時差は分の 10 進（-720..840）。ランチャーは読めなければ既定の +540 を使う
                char *end = NULL;
                long offset = argc > 2 ? strtol(argv[2], &end, 10) : 0;
                if (argc > 2 && (end == argv[2] || *end || offset < -720 || offset > 840)) {
                    printf("usage: private <base-url> [utc-offset-min] | private clear\n");
                } else if (write_storage_str(PRIVATE_BASE_FILE, argv[1]) != 0 ||
                           (argc > 2 && write_storage_str(PRIVATE_OFFSET_FILE, argv[2]) != 0)) {
                    printf("private: write failed\n");
                } else {
                    printf("private saved: %s\n", argv[1]);
                    if (argc > 2) printf("utc offset saved: %ld\n", offset);
                }
            }
        } else if (!strcmp(argv[0], "update")) {
            s_update_requested = true;
            printf("update requested\n");
        } else if (!strcmp(argv[0], "power")) {
            power_report();
        } else if (!strcmp(argv[0], "reboot")) {
            esp_restart();
        } else {
            printf("commands: wifi, private, update, power, reboot\n");
        }
    }
}

// ---------------------------------------------------------------------------

static void rust_task(void *arg) {
    wasmos_main();  // 戻らない
}

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    display_init();
    power_init();
    power_report();
    audio_init();
    storage_init();

    s_http_queue = xQueueCreate(HTTP_SLOTS, sizeof(int));
    xTaskCreate(http_task, "http", 8192, NULL, 5, NULL);
    wifi_init();
    console_init();
    xTaskCreate(console_task, "console", 4096, NULL, 3, NULL);

    // wasmtime（Pulley インタプリタ）は再帰が深いので大きめのスタックを PSRAM に取る
    // （SPIRAM_XIP_FROM_PSRAM なのでフラッシュ書き込み中も PSRAM は読める）
    xTaskCreatePinnedToCoreWithCaps(rust_task, "wasmos", 256 * 1024, NULL, 4, NULL, 1,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
