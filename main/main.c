#include "esp_log.h"

#include "net.h"
#include "usbh.h"
#include "usbip.h"

void app_main(void)
{
    ESP_LOGI("main", "esp-ipusb starting");
    usbh_start();
    if (net_start()) {
        usbip_start();
    }
}
