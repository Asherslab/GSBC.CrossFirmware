// GSBC CrossFirmware: WLED's half of the hand-over.
//
// The sleep firmware starts WLED by pointing the bootloader at WLED's slot and writing its own slot
// name to NVS ("xfw"/"ret"). At start-up this points the bootloader straight back, so WLED runs
// until the next reset (power cycle, reboot from the UI, saving settings), and that reset boots
// the sleep firmware again, which asks GitHub whether to come back here.
#include "wled.h"
#include <Preferences.h>
#include <esp_ota_ops.h>

class CrossFirmwareReturn : public Usermod {
  String returnSlot;

 public:
  void setup() override {
    Preferences p;
    if (!p.begin("xfw", false)) return;
    returnSlot = p.getString("ret", "");
    p.remove("ret");
    p.end();
    if (!returnSlot.length()) return;
    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, returnSlot.c_str());
    if (!part || esp_ota_set_boot_partition(part) != ESP_OK) returnSlot = "";
  }

  void loop() override {}

  void addToJsonInfo(JsonObject &root) override {
    JsonObject user = root["u"];
    if (user.isNull()) user = root.createNestedObject("u");
    JsonArray row = user.createNestedArray(F("Next boot"));
    row.add(returnSlot.length() ? F("sleep firmware") : F("WLED (not started by the sleep firmware)"));
  }

  uint16_t getId() override { return USERMOD_ID_UNSPECIFIED; }
};

static CrossFirmwareReturn xfw_return;
REGISTER_USERMOD(xfw_return);
