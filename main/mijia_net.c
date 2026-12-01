// Standalone enrollment for a test device. User-facing state and LAN writes stay in mijia.c.
#include "mijia_net.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "mijia.h"
#include "nvs.h"
#include "plug_logic.h"

#define REPLY_MAX 4096
#define NVS_NS "yk_homeswitch"
#define NVS_KEY "mijia_https"
#define PAIRING_PATH "/mijia/v1/pairing"
#define PILOT_CA_MAX 512

static const char *TAG = "mijia-net";
static const char ALNUM[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_";

typedef struct {
    char url[128];
    char token[65];
    char region[3];
    char address[16];
    uint16_t ca_len;
    uint8_t ca[PILOT_CA_MAX];
} net_config_t;

typedef struct {
    char body[REPLY_MAX];
    size_t used;
    bool overflow;
} response_t;

static SemaphoreHandle_t s_lock;
static net_config_t s_config;
static uint8_t s_pending_ca[PILOT_CA_MAX];
static size_t s_pending_ca_len;
static bool s_running;

static const char *str(const cJSON *json, const char *key) {
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, key));
}

static void wipe(void *data, size_t length) {
    volatile unsigned char *p = data;
    while (length--) *p++ = 0;
}

static bool url_ok(const char *url) {
    if (!url || strlen(url) >= sizeof(s_config.url) || strncmp(url, "https://", 8)) return false;
    const char *host = url + 8;
    size_t n = strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-");
    return n && memchr(host, '.', n) && !strcmp(host + n, PAIRING_PATH);
}

static bool token_ok(const char *token) {
    if (!token) return false;
    const size_t size = strlen(token);
    return size >= 32 && size < sizeof(s_config.token) && strspn(token, ALNUM) == size;
}

static bool region_ok(const char *region) {
    static const char *const regions[] = {"cn", "de", "us", "ru", "tw", "sg", "in", "i2"};
    if (!region) return false;
    for (size_t i = 0; i < sizeof(regions) / sizeof(regions[0]); i++)
        if (!strcmp(region, regions[i])) return true;
    return false;
}

void mijia_net_init(void) {
    s_lock = xSemaphoreCreateMutex();
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) != ESP_OK) return;
    size_t len = sizeof(s_config);
    if (nvs_get_blob(nvs, NVS_KEY, &s_config, &len) != ESP_OK ||
        (len != sizeof(s_config) && len != offsetof(net_config_t, ca_len) && len != offsetof(net_config_t, address)) ||
        !memchr(s_config.url, 0, sizeof(s_config.url)) || !memchr(s_config.token, 0, sizeof(s_config.token)) ||
        !memchr(s_config.region, 0, sizeof(s_config.region)) ||
        !memchr(s_config.address, 0, sizeof(s_config.address)) ||
        s_config.ca_len > sizeof(s_config.ca) ||
        (s_config.address[0] && !plug_ip_ok(s_config.address)) ||
        !url_ok(s_config.url) || !token_ok(s_config.token) || !region_ok(s_config.region)) wipe(&s_config, sizeof(s_config));
    nvs_close(nvs);
}

bool mijia_net_configured(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool configured = s_config.url[0] != 0;
    xSemaphoreGive(s_lock);
    return configured;
}

esp_err_t mijia_net_prepare_ca(const cJSON *args) {
    const char *base64 = str(args, "ca");
    if (!base64 || !*base64) return ESP_ERR_INVALID_ARG;
    uint8_t certificate[PILOT_CA_MAX];
    size_t len;
    if (mbedtls_base64_decode(certificate, sizeof(certificate), &len,
                              (const unsigned char *)base64, strlen(base64)) || !len) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_pending_ca, certificate, len);
    s_pending_ca_len = len;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t mijia_net_configure(const cJSON *args) {
    const char *url = str(args, "url");
    const char *address = str(args, "address");
    // The SDK recognizes "password" as a secret and refuses it on an echoed console line.
    const char *token = str(args, "password");
    const char *region = str(args, "region");
    if (!region) region = "cn";
    if (!url_ok(url) || !token_ok(token) || !region_ok(region) ||
        (address && !plug_ip_ok(address))) return ESP_ERR_INVALID_ARG;
    net_config_t config = {0};
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(args, "local_ca"))) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        config.ca_len = (uint16_t)s_pending_ca_len;
        memcpy(config.ca, s_pending_ca, config.ca_len);
        xSemaphoreGive(s_lock);
        if (!config.ca_len) return ESP_ERR_INVALID_ARG;
    }
    strcpy(config.url, url);
    strcpy(config.token, token);
    strcpy(config.region, region);
    if (address) strcpy(config.address, address);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, NVS_KEY, &config, sizeof(config));
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_config = config;
        xSemaphoreGive(s_lock);
    }
    wipe(&config, sizeof(config));
    return err;
}

static esp_err_t on_http(esp_http_client_event_t *event) {
    if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    response_t *res = event->user_data;
    const size_t length = (size_t)event->data_len;
    if (length >= sizeof(res->body) - res->used) {
        res->overflow = true;
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(res->body + res->used, event->data, length);
    res->used += length;
    res->body[res->used] = 0;
    return ESP_OK;
}

static cJSON *request(esp_http_client_handle_t client, response_t *res, const char *body) {
    wipe(res->body, res->used);
    res->used = 0;
    res->overflow = false;
    res->body[0] = 0;
    esp_http_client_set_post_field(client, body, (int)strlen(body));
    const esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    if (err != ESP_OK || status != 200 || res->overflow) {
        ESP_LOGW(TAG, "authorization HTTP request: %s (%d)", esp_err_to_name(err), status);
        return NULL;
    }
    return cJSON_ParseWithLengthOpts(res->body, res->used + 1, NULL, true);
}

static esp_err_t step(cJSON *args, const char *op, uint32_t run, cJSON *reply) {
    const bool own = args == NULL;
    if (own) args = cJSON_CreateObject();
    const char *code = NULL;
    cJSON_DeleteItemFromObjectCaseSensitive(args, "op");
    cJSON_DeleteItemFromObjectCaseSensitive(args, "run");
    const bool ok = args && cJSON_AddStringToObject(args, "op", op) && cJSON_AddNumberToObject(args, "run", run);
    esp_err_t err = ok ? mijia_command(args, reply, &code) : ESP_ERR_NO_MEM;
    if (own) cJSON_Delete(args);
    return err;
}

static bool active(uint32_t run) {
    const mijia_status_t status = mijia_status(NULL);
    return status.run == run && status.phase != MIJIA_FAILED;
}

static bool display_qr(cJSON *reply, uint32_t run) {
    cJSON *qr = cJSON_GetObjectItemCaseSensitive(reply, "qr");
    const cJSON *seconds = cJSON_GetObjectItemCaseSensitive(reply, "seconds");
    return cJSON_IsObject(qr) && cJSON_IsNumber(seconds) &&
           cJSON_AddNumberToObject(qr, "seconds", seconds->valuedouble) &&
           step(qr, "qr", run, NULL) == ESP_OK && step(qr, "qr_chunk", run, NULL) == ESP_OK;
}

static int probe_page(cJSON *reply, uint32_t run, int offset) {
    cJSON *devices = cJSON_GetObjectItemCaseSensitive(reply, "devices");
    if (!cJSON_IsArray(devices)) return -1;
    cJSON *plug;
    bool ok = true;
    cJSON_ArrayForEach(plug, devices) {
        cJSON *token = cJSON_GetObjectItemCaseSensitive(plug, "token");
        if (ok && active(run) && mijia_status(NULL).found < 16) {
            if (!cJSON_IsObject(plug) || step(plug, "probe", run, NULL) != ESP_OK) ok = false;
        }
        if (cJSON_IsString(token)) wipe(token->valuestring, strlen(token->valuestring));
    }
    const cJSON *next = cJSON_GetObjectItemCaseSensitive(reply, "next");
    if (!ok || !active(run)) return -1;
    if (!next || mijia_status(NULL).found >= 16) return 0;
    if (!cJSON_IsNumber(next) || next->valueint <= offset || next->valueint > 100000) return -1;
    return next->valueint;
}

static bool poll_authorization(esp_http_client_handle_t client, response_t *res, const char *session, uint32_t run) {
    char body[128];
    bool shown = false, verified = false;
    int offset = 0, failures = 0;
    while (active(run)) {
        snprintf(body, sizeof(body), "{\"op\":\"poll\",\"session\":\"%s\",\"offset\":%d}", session, offset);
        cJSON *reply = request(client, res, body);
        const char *phase = str(reply, "phase");
        bool ok = true, done = false;
        if (!phase) {
            ok = ++failures < 3;
        } else {
            failures = 0;
            const bool ready = !strcmp(phase, "ready");
            if (!strcmp(phase, "starting")) {
                // The service is getting a QR code.
            } else if (!strcmp(phase, "scan")) {
                if (!shown) ok = shown = display_qr(reply, run);
            } else if (ready || !strcmp(phase, "authorized")) {
                if (!verified) ok = verified = step(NULL, "verify", run, NULL) == ESP_OK;
                if (ok && ready) {
                    offset = probe_page(reply, run, offset);
                    ok = offset >= 0;
                    if (!offset) done = ok = step(NULL, "ready", run, NULL) == ESP_OK;
                }
            } else {
                ok = false;
            }
        }
        cJSON_Delete(reply);
        if (!ok || done) return done;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

static void run(void *arg) {
    (void)arg;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    net_config_t config = s_config;
    xSemaphoreGive(s_lock);

    cJSON *started = cJSON_CreateObject();
    uint32_t run_id = 0;
    if (started && step(NULL, "start", 0, started) == ESP_OK) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(started, "run");
        if (cJSON_IsNumber(item)) run_id = (uint32_t)item->valuedouble;
    }
    cJSON_Delete(started);
    if (run_id) {
        bool finished = false;
        char hostname[sizeof(config.url)] = "";
        char address_url[sizeof("https://" PAIRING_PATH) + sizeof(config.address)];
        const char *target = config.url;
        if (config.address[0]) {
            const char *host = config.url + sizeof("https://") - 1;
            memcpy(hostname, host, (size_t)(strchr(host, '/') - host));
            snprintf(address_url, sizeof(address_url), "https://%s" PAIRING_PATH, config.address);
            target = address_url;
        }
        response_t *res = heap_caps_calloc(1, sizeof(*res), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        esp_http_client_handle_t client = res ? esp_http_client_init(&(esp_http_client_config_t){
            .url = target, .method = HTTP_METHOD_POST, .timeout_ms = 8000, .disable_auto_redirect = true,
            .common_name = hostname[0] ? hostname : NULL,
            .cert_pem = config.ca_len ? (const char *)config.ca : NULL,
            .cert_len = config.ca_len, .crt_bundle_attach = config.ca_len ? NULL : esp_crt_bundle_attach,
            .event_handler = on_http, .user_data = res,
        }) : NULL;
        if (client) {
            if (hostname[0]) esp_http_client_set_header(client, "Host", hostname);
            char authorization[sizeof(config.token) + 7];
            snprintf(authorization, sizeof(authorization), "Bearer %s", config.token);
            esp_http_client_set_header(client, "Authorization", authorization);
            wipe(authorization, sizeof(authorization));
            esp_http_client_set_header(client, "Content-Type", "application/json");
            char start[96];
            snprintf(start, sizeof(start), "{\"op\":\"start\",\"region\":\"%s\",\"attempt\":%" PRIu32 "}", config.region, run_id);
            cJSON *reply = NULL;
            for (int tries = 0; tries < 3 && !reply && active(run_id); tries++) {
                if (tries) vTaskDelay(pdMS_TO_TICKS(1000));
                reply = request(client, res, start);
            }
            const char *id = str(reply, "session");
            char session[33] = {0};
            if (id && strlen(id) == 32 && strspn(id, ALNUM) == 32) strcpy(session, id);
            cJSON_Delete(reply);
            if (session[0]) {
                ESP_LOGI(TAG, "standalone authorization started");
                finished = poll_authorization(client, res, session, run_id);
                char body[80];
                snprintf(body, sizeof(body), "{\"op\":\"close\",\"session\":\"%s\"}", session);
                cJSON_Delete(request(client, res, body));
            }
            esp_http_client_cleanup(client);
        }
        if (res) {
            wipe(res, sizeof(*res));
            heap_caps_free(res);
        }
        if (finished) ESP_LOGI(TAG, "standalone synchronization completed");
        else if (active(run_id)) step(NULL, "failed", run_id, NULL);
    }
    wipe(&config, sizeof(config));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_running = false;
    xSemaphoreGive(s_lock);
    vTaskDelete(NULL);
}

void mijia_net_start(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_running && s_config.url[0]) {
        s_running = xTaskCreate(run, "mijia-https", 8192, NULL, 3, NULL) == pdPASS;
    }
    xSemaphoreGive(s_lock);
}
