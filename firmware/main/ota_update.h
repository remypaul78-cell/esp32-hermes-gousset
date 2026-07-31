#pragma once
#ifdef __cplusplus
extern "C" {
#endif

void ota_start(void);
bool ota_check_and_update(void);
const char *ota_get_version(void);
const char *ota_get_partition_label(void);
void ota_set_wifi_connected(bool connected);

#ifdef __cplusplus
}
#endif