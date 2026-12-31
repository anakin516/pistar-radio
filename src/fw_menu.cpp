#include "fw_menu.h"

#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_app_desc.h>
#include <esp_system.h>

#include "log.h"

namespace fwmenu {

/* 分区表里的标签是 app0/app1, 子类型才是 ota_0/ota_1 -> 必须按子类型找 */
static const esp_partition_t* partBySubtype(esp_partition_subtype_t st) {
  return esp_partition_find_first(ESP_PARTITION_TYPE_APP, st, NULL);
}

bool bootloader_installed() {
  const esp_partition_t* p = partBySubtype(ESP_PARTITION_SUBTYPE_APP_OTA_1);
  if (!p) return false;
  esp_app_desc_t desc;
  return esp_ota_get_partition_description(p, &desc) == ESP_OK;
}

const char* bootloader_version() {
  static char ver[32] = "";
  ver[0] = 0;
  const esp_partition_t* p = partBySubtype(ESP_PARTITION_SUBTYPE_APP_OTA_1);
  if (!p) return ver;
  esp_app_desc_t desc;
  if (esp_ota_get_partition_description(p, &desc) != ESP_OK) return ver;
  snprintf(ver, sizeof(ver), "%s", desc.version);
  return ver;
}

const char* current_slot() {
  const esp_partition_t* p = esp_ota_get_running_partition();
  return p ? p->label : "?";
}

bool switch_to_bootloader(char* msg, size_t msglen) {
  if (msg && msglen) msg[0] = 0;
  const esp_partition_t* p = partBySubtype(ESP_PARTITION_SUBTYPE_APP_OTA_1);
  if (!p) {
    if (msg) snprintf(msg, msglen, "找不到引导槽 ota_1");
    return false;
  }
  esp_app_desc_t desc;
  if (esp_ota_get_partition_description(p, &desc) != ESP_OK) {
    if (msg) snprintf(msg, msglen, "引导槽里还没有有效固件");
    return false;
  }
  esp_err_t err = esp_ota_set_boot_partition(p);
  if (err != ESP_OK) {
    if (msg) snprintf(msg, msglen, "切换启动分区失败 0x%x", (unsigned)err);
    LOG_PRINTF("[FWMENU] esp_ota_set_boot_partition(ota_1) 失败 0x%x\n", (unsigned)err);
    return false;
  }
  LOG_PRINTLN("[FWMENU] 启动分区已切到 ota_1 (引导程序), 即将重启");
  if (msg) snprintf(msg, msglen, "正在进入引导程序");
  return true;
}

/*
 * 把"下一次启动"指向 app1 引导程序, 但不重启。
 * 业务固件每次启动都做一遍: 这样断电再上电就会回到引导界面选固件,
 * 而本次运行完全不受影响。
 * 注意: 必须在 esp_ota_mark_app_valid_cancel_rollback() 之后调用。
 */
bool arm_next_boot_to_bootloader() {
  const esp_partition_t* p = partBySubtype(ESP_PARTITION_SUBTYPE_APP_OTA_1);
  if (!p) return false;
  esp_app_desc_t desc;
  if (esp_ota_get_partition_description(p, &desc) != ESP_OK) return false;
  esp_err_t err = esp_ota_set_boot_partition(p);
  if (err != ESP_OK) {
    LOG_PRINTF("[FWMENU] 设置下次启动回引导界面失败 0x%x\n", (unsigned)err);
    return false;
  }
  return true;
}

} // namespace fwmenu
