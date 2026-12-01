#pragma once

#include <stdbool.h>

#include "cJSON.h"
#include "esp_err.h"

void mijia_net_init(void);
bool mijia_net_configured(void);
esp_err_t mijia_net_configure(const cJSON *args);
esp_err_t mijia_net_prepare_ca(const cJSON *args);
void mijia_net_start(void);
