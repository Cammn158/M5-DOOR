#pragma once
#include <cstdio>
#define ESP_LOGI(tag, ...) (std::printf("  %s: ", tag), std::printf(__VA_ARGS__), std::printf("\n"))
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE ESP_LOGI
