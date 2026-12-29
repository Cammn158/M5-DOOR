#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if __has_include("contracts/door_service.h")
#include "contracts/door_service.h"
#else
#include "door_service.h"
#endif

#define CRYPTO_TIMING_SAFE 1

esp_err_t door_auth_init(void);
void door_auth_reset_all_limits_and_sessions(void);
void door_auth_reset_member_failures(void);
void door_auth_reset_admin_bucket_and_sessions(void);

bool door_auth_timing_safe_equal(const char* a, size_t a_len, const char* b, size_t b_len);
// A first password made on the device, so none is written in the code. size counts the ending 0.
void door_auth_random_password(char* out, size_t size);
esp_err_t door_auth_hash_secret(const char* secret, char out_salt[33], char out_hash[65]);
bool door_auth_verify_secret(const char* secret,
                             const char salt[33],
                             const char expected_hash[65]);

uint32_t door_auth_member_lock_remaining_sec(void);
