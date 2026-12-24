#include "face_access.h"

// Waveshare 4B connects to AtomS3R-Cam via NUC Hub over Wi-Fi (no Grove UART camera attached).
// Keep minimal stubs so shared door_config / api_handlers compile cleanly.

esp_err_t face_access_init(bool /*start_uart_task*/) { return ESP_OK; }
void face_access_deinit(void) {}
uint16_t face_access_get_enrolled_count(void) { return 0; }
bool face_access_is_cam_online(void) { return false; }
esp_err_t face_access_clear_all(void) { return ESP_OK; }

esp_err_t door_face_enroll(const char* /*name*/, int* /*out_id*/) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t door_face_delete(int /*id*/) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t door_face_list(FaceRecord* /*out_list*/, size_t /*max_items*/, size_t* out_count, bool* out_cam_online, bool* out_auto_unlock) {
    if (out_count) *out_count = 0;
    if (out_cam_online) *out_cam_online = false;
    if (out_auto_unlock) *out_auto_unlock = false;
    return ESP_OK;
}
esp_err_t door_face_process_uart_line(const char* /*json_line*/) { return ESP_OK; }
esp_err_t door_face_set_cam_rotation(int /*deg*/) { return ESP_OK; }
int door_face_get_cam_rotation(void) { return 90; }
esp_err_t door_face_set_any_face_unlock(bool /*enabled*/) { return ESP_OK; }
bool door_face_get_any_face_unlock(void) { return false; }
esp_err_t door_face_set_preview(bool /*enabled*/, const char* /*label*/) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t door_face_get_preview_jpeg(uint8_t* /*out_buf*/, size_t /*max_len*/, size_t* out_len) {
    if (out_len) *out_len = 0;
    return ESP_ERR_NOT_FOUND;
}
