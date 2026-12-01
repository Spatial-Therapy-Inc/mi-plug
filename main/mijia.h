#pragma once

#include "cJSON.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#define MIJIA_QR_MODULES_MAX 61
#define MIJIA_QR_BYTES ((MIJIA_QR_MODULES_MAX * MIJIA_QR_MODULES_MAX + 7) / 8)

typedef enum { MIJIA_IDLE, MIJIA_STARTING, MIJIA_SCAN, MIJIA_VERIFY, MIJIA_READY, MIJIA_FAILED } mijia_phase_t;

typedef struct {
    uint8_t size;
    uint8_t bits[MIJIA_QR_BYTES];
} mijia_qr_t;

typedef struct {
    mijia_phase_t phase;
    uint32_t run;
    int found, synced;
} mijia_status_t;

void mijia_init(void);
void mijia_reset(bool setup_open);
mijia_status_t mijia_status(mijia_qr_t *qr);
esp_err_t mijia_command(const cJSON *args, cJSON *reply, const char **code);
