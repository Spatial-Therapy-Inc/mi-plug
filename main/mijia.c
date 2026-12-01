// A single setup session shared by the round screen and USB companion.
#include "mijia.h"

#include <string.h>

#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mi_plug.h"
#include "miio_lan.h"
#include "mp_crypto.h"

#define CANDIDATE_MAX 16

static SemaphoreHandle_t s_lock;
static bool s_open;
static uint32_t s_run;
static mijia_phase_t s_phase;
static int s_found, s_synced;
static mijia_qr_t s_qr;
static size_t s_qr_written;
static int64_t s_qr_until;
static struct {
    plug_t plug;
    bool on;
} s_choices[CANDIDATE_MAX];

static const char *str(const cJSON *args, const char *key) {
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, key));
}

static uint32_t number(const cJSON *args, const char *key) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 1 || item->valuedouble > UINT32_MAX) return 0;
    uint32_t n = (uint32_t)item->valuedouble;
    return item->valuedouble == n ? n : 0;
}

static void clear_qr(void) {
    memset(&s_qr, 0, sizeof(s_qr));
    s_qr_written = 0;
    s_qr_until = 0;
}

static void set_phase(mijia_phase_t phase) {
    if (phase != MIJIA_SCAN) clear_qr();
    if (phase == MIJIA_STARTING || phase == MIJIA_FAILED || phase == MIJIA_IDLE) {
        memset(s_choices, 0, sizeof(s_choices));
        s_found = s_synced = 0;
    }
    s_phase = phase;
}

static void expire_qr(void) {
    if (s_phase == MIJIA_SCAN && esp_timer_get_time() >= s_qr_until) set_phase(MIJIA_FAILED);
}

void mijia_init(void) { s_lock = xSemaphoreCreateMutex(); }

void mijia_reset(bool setup_open) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_open = setup_open;
    s_run = 0;
    set_phase(MIJIA_IDLE);
    xSemaphoreGive(s_lock);
}

mijia_status_t mijia_status(mijia_qr_t *qr) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    expire_qr();
    if (qr && s_phase == MIJIA_SCAN) *qr = s_qr;
    const mijia_status_t status = {.phase = s_phase, .run = s_run, .found = s_found, .synced = s_synced};
    xSemaphoreGive(s_lock);
    return status;
}

static bool qr_chunk(const char *hex) {
    const size_t total = ((size_t)s_qr.size * s_qr.size + 7) / 8;
    const size_t len = hex ? strlen(hex) : 0;
    if (!len || len % 2 || s_qr_written + len / 2 > total ||
        !mp_hex_decode(hex, s_qr.bits + s_qr_written, len / 2)) return false;
    s_qr_written += len / 2;
    if (s_qr_written == total) set_phase(MIJIA_SCAN);
    return true;
}

static bool copy_plug(plug_t *p, const cJSON *args) {
    const char *name = str(args, "name"), *ip = str(args, "ip"), *token = str(args, "token"), *model = str(args, "model");
    p->device_id = number(args, "id");
    if (!p->device_id || !name || strlen(name) >= sizeof(p->name) || !ip || strlen(ip) >= sizeof(p->ip) ||
        !token || strlen(token) != 32 || !model || !*model || strlen(model) >= sizeof(p->model)) return false;
    strcpy(p->name, name);
    strcpy(p->ip, *ip ? ip : "0.0.0.0");
    strcpy(p->token, token);
    strcpy(p->model, model);
    p->siid = 2;
    p->piid = 1;
    return plug_check(p) == NULL;
}

/** With the session lock held. Release it during the UDP read so the screen stays responsive. */
static esp_err_t probe(const cJSON *args, cJSON *reply, uint32_t run) {
    plug_t p = {0};
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (copy_plug(&p, args)) {
        bool on = false;
        xSemaphoreGive(s_lock);
        const bool reachable = miio_lan_verify(&p, &on) == ESP_OK;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        err = ESP_ERR_INVALID_STATE;
        if (s_run == run && s_phase == MIJIA_VERIFY) {
            int at = 0;
            while (at < CANDIDATE_MAX && s_choices[at].plug.device_id &&
                   s_choices[at].plug.device_id != p.device_id) at++;
            if (reachable && at < CANDIDATE_MAX) {
                if (!s_choices[at].plug.device_id) s_found++;
                s_choices[at].plug = p;
                s_choices[at].on = on;
            }
            if (reply) {
                cJSON_AddBoolToObject(reply, "full", at == CANDIDATE_MAX);
                cJSON_AddBoolToObject(reply, "reachable", reachable && at < CANDIDATE_MAX);
            }
            err = ESP_OK;
        }
    }
    memset(&p, 0, sizeof(p));
    return err;
}

esp_err_t mijia_command(const cJSON *args, cJSON *reply, const char **code) {
    const char *op = str(args, "op");
    const uint32_t run = number(args, "run");
    esp_err_t err = ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    expire_qr();
    if (!s_open || !op) {
        // The user must open setup on the round screen first.
    } else if (!strcmp(op, "start")) {
        s_run = esp_random() | 1;
        set_phase(MIJIA_STARTING);
        cJSON_AddNumberToObject(reply, "run", s_run);
        err = ESP_OK;
    } else if (run && run == s_run) {
        if (s_phase == MIJIA_STARTING && !strcmp(op, "qr")) {
            uint32_t size = number(args, "size");
            uint32_t seconds = number(args, "seconds");
            err = ESP_ERR_INVALID_ARG;
            if (size >= 21 && size <= MIJIA_QR_MODULES_MAX && size % 4 == 1 && seconds && seconds <= 300) {
                clear_qr();
                s_qr.size = (uint8_t)size;
                s_qr_until = esp_timer_get_time() + (int64_t)seconds * 1000000;
                err = ESP_OK;
            }
        } else if (s_phase == MIJIA_STARTING && !strcmp(op, "qr_chunk")) {
            err = qr_chunk(str(args, "hex")) ? ESP_OK : ESP_ERR_INVALID_ARG;
        } else if (s_phase == MIJIA_SCAN && !strcmp(op, "verify")) {
            set_phase(MIJIA_VERIFY);
            err = ESP_OK;
        } else if (s_phase == MIJIA_VERIFY && !strcmp(op, "probe")) {
            err = probe(args, reply, run);
        } else if (s_phase == MIJIA_VERIFY && !strcmp(op, "ready")) {
            for (int i = 0; i < CANDIDATE_MAX; i++) {
                plug_t *p = &s_choices[i].plug;
                if (p->device_id && mp_add_verified(p, s_choices[i].on) == ESP_OK) s_synced++;
            }
            memset(s_choices, 0, sizeof(s_choices));
            set_phase(MIJIA_READY);
            if (reply) cJSON_AddNumberToObject(reply, "synced", s_synced);
            err = ESP_OK;
        } else if (s_phase != MIJIA_READY && !strcmp(op, "failed")) {
            set_phase(MIJIA_FAILED);
            err = ESP_OK;
        }
    }
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) *code = err == ESP_ERR_INVALID_ARG ? "BAD_PAIRING_DATA" : "SETUP_CLOSED";
    return err;
}
