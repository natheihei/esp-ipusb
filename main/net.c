#include <assert.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"

#include "net.h"

static const char *TAG = "net";

#if CONFIG_IPUSB_NET_ETH

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_eth.h"
#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"
#include "esp_mac.h"

// Native SPI2 IOMUX pins (10-13) avoid GPIO matrix routing delay so we can
// clock the W5500 cleanly, with RST and INT on adjacent safe GPIOs.
#define W5500_SPI_HOST      SPI2_HOST
#define W5500_SPI_CLOCK_HZ  (40 * 1000 * 1000)
#define W5500_GPIO_RST      9
#define W5500_GPIO_CS       10
#define W5500_GPIO_MOSI     11
#define W5500_GPIO_SCLK     12
#define W5500_GPIO_MISO     13
#define W5500_GPIO_INT      14

// espressif/wiznet_common 1.1.0 sets W5500 INTLEVEL (common register 0x0013)
// to 0xFFFF (~1.75 ms) so it won't miss an edge, which holds off back-to-back
// RX interrupts for 1.75 ms under load. Override that single write to ~10 us:
// plenty wide for ESP32 GPIO edge detection without stalling 1 ms USB/IP polls.
#define W5500_INTLEVEL_CMD  0x0013
#define W5500_INTLEVEL_ADDR 0x04    // BSB=0 (common reg), RWB=1 (write), OM=0 (VDM)
#define W5500_INTLEVEL_FAST 0x0180  // 384 * 4 / 150 MHz ~= 10.2 us

typedef struct {
    spi_device_handle_t hdl;
    SemaphoreHandle_t lock;
} w5500_spi_t;

static void *w5500_spi_init(const void *cfg)
{
    const spi_device_interface_config_t *dev_cfg = cfg;
    w5500_spi_t *spi = calloc(1, sizeof(*spi));
    assert(spi);
    ESP_ERROR_CHECK(spi_bus_add_device(W5500_SPI_HOST, dev_cfg, &spi->hdl));
    // W5500 is the only device on SPI2: acquire the bus once to skip per-op lock overhead.
    ESP_ERROR_CHECK(spi_device_acquire_bus(spi->hdl, portMAX_DELAY));
    spi->lock = xSemaphoreCreateMutex();
    assert(spi->lock);
    return spi;
}

static esp_err_t w5500_spi_deinit(void *ctx)
{
    w5500_spi_t *spi = ctx;
    spi_device_release_bus(spi->hdl);
    spi_bus_remove_device(spi->hdl);
    vSemaphoreDelete(spi->lock);
    free(spi);
    return ESP_OK;
}

static esp_err_t w5500_spi_read(void *ctx, uint32_t cmd, uint32_t addr,
                                void *data, uint32_t len)
{
    w5500_spi_t *spi = ctx;
    spi_transaction_t t = {
        .flags = len <= 4 ? SPI_TRANS_USE_RXDATA : 0,
        .cmd = cmd,
        .addr = addr,
        .length = 8 * len,
        .rx_buffer = len <= 4 ? NULL : data,
    };
    xSemaphoreTake(spi->lock, portMAX_DELAY);
    esp_err_t err = spi_device_polling_transmit(spi->hdl, &t);
    xSemaphoreGive(spi->lock);
    if (err == ESP_OK && len <= 4) {
        memcpy(data, t.rx_data, len);
    }
    return err;
}

static esp_err_t w5500_spi_write(void *ctx, uint32_t cmd, uint32_t addr,
                                 const void *data, uint32_t len)
{
    w5500_spi_t *spi = ctx;
    uint8_t fast[2];
    if (cmd == W5500_INTLEVEL_CMD && addr == W5500_INTLEVEL_ADDR && len == 2) {
        fast[0] = W5500_INTLEVEL_FAST >> 8;
        fast[1] = W5500_INTLEVEL_FAST & 0xff;
        data = fast;
        ESP_LOGI(TAG, "W5500 INTLEVEL overridden to 0x%04x (~10 us)", W5500_INTLEVEL_FAST);
    }
    spi_transaction_t t = {
        .flags = len <= 4 ? SPI_TRANS_USE_TXDATA : 0,
        .cmd = cmd,
        .addr = addr,
        .length = 8 * len,
        .tx_buffer = len <= 4 ? NULL : data,
    };
    if (len <= 4) {
        memcpy(t.tx_data, data, len);
    }
    xSemaphoreTake(spi->lock, portMAX_DELAY);
    esp_err_t err = spi_device_polling_transmit(spi->hdl, &t);
    xSemaphoreGive(spi->lock);
    return err;
}

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == ETH_EVENT && id == ETHERNET_EVENT_CONNECTED) {
        esp_eth_handle_t eth = *(esp_eth_handle_t *)data;
        uint8_t mac[6] = { 0 };
        eth_speed_t speed = ETH_SPEED_10M;
        eth_duplex_t duplex = ETH_DUPLEX_HALF;
        esp_eth_ioctl(eth, ETH_CMD_G_MAC_ADDR, mac);
        esp_eth_ioctl(eth, ETH_CMD_G_SPEED, &speed);
        esp_eth_ioctl(eth, ETH_CMD_G_DUPLEX_MODE, &duplex);
        ESP_LOGI(TAG, "Ethernet link up (%d Mbps, %s duplex, MAC %02x:%02x:%02x:%02x:%02x:%02x)",
                 speed == ETH_SPEED_100M ? 100 : 10,
                 duplex == ETH_DUPLEX_FULL ? "full" : "half",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else if (base == ETH_EVENT && id == ETHERNET_EVENT_DISCONNECTED) {
        ESP_LOGW(TAG, "Ethernet link down");
    } else if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "Ethernet up, address " IPSTR ", gateway " IPSTR,
                 IP2STR(&e->ip_info.ip), IP2STR(&e->ip_info.gw));
    }
}

bool net_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&netif_cfg);
    assert(netif);
    esp_netif_set_hostname(netif, "esp-ipusb");

    // W5500 uses an active-low INT GPIO; install the ISR service on core 0
    // (where app_main runs) so interrupts stay off core 1.
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }

    spi_bus_config_t bus_cfg = {
        .miso_io_num = W5500_GPIO_MISO,
        .mosi_io_num = W5500_GPIO_MOSI,
        .sclk_io_num = W5500_GPIO_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(W5500_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t spi_dev_cfg = {
        .command_bits = 16,     // W5500 16-bit offset phase
        .address_bits = 8,      // W5500 8-bit control phase
        .mode = 0,
        .clock_speed_hz = W5500_SPI_CLOCK_HZ,
        .spics_io_num = W5500_GPIO_CS,
        .queue_size = 20,
    };

    eth_w5500_config_t w5500_cfg = ETH_W5500_DEFAULT_CONFIG(W5500_SPI_HOST, &spi_dev_cfg);
    w5500_cfg.base.int_gpio_num = W5500_GPIO_INT;
    w5500_cfg.base.custom_spi_driver = (eth_spi_custom_driver_config_t) {
        .config = &spi_dev_cfg,
        .init = w5500_spi_init,
        .deinit = w5500_spi_deinit,
        .read = w5500_spi_read,
        .write = w5500_spi_write,
    };

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    // Pin the W5500 RX task to core 0 so core 1 remains dedicated to USB and USB/IP.
    mac_cfg.flags |= ETH_MAC_FLAG_PIN_TO_CORE;

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = ESP_ETH_PHY_ADDR_AUTO;
    phy_cfg.reset_gpio_num = W5500_GPIO_RST;

    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500_cfg, &mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_cfg);
    assert(mac && phy);

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth = NULL;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &eth));

    // The W5500 has no factory-programmed MAC address; derive a stable locally
    // administered address from the ESP32-S3's factory eFuse MAC.
    uint8_t base_mac[6] = { 0 };
    uint8_t eth_mac[6] = { 0 };
    ESP_ERROR_CHECK(esp_efuse_mac_get_default(base_mac));
    ESP_ERROR_CHECK(esp_derive_local_mac(eth_mac, base_mac));
    ESP_ERROR_CHECK(esp_eth_ioctl(eth, ETH_CMD_S_MAC_ADDR, eth_mac));

    ESP_ERROR_CHECK(esp_netif_attach(netif, esp_eth_new_netif_glue(eth)));
    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_eth_event, NULL));
    ESP_ERROR_CHECK(esp_eth_start(eth));
    return true;
}

#elif CONFIG_IPUSB_NET_WIFI

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "secrets.h"

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason %d), retrying", d->reason);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        wifi_ap_record_t ap = { 0 };
        esp_wifi_sta_get_ap_info(&ap);
        ESP_LOGI(TAG, "Wi-Fi up, address " IPSTR ", channel %d, signal %d dBm",
                 IP2STR(&e->ip_info.ip), ap.primary, ap.rssi);
    }
}

bool net_start(void)
{
    if (strcmp(WIFI_SSID, "CHANGE_ME") == 0) {
        ESP_LOGE(TAG, "Wi-Fi is not configured: fill in main/secrets.h and rebuild");
        return false;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(netif, "esp-ipusb");

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL));

    wifi_config_t config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASSWORD,
            // On a mesh network, pick the strongest access point, not the first one heard.
            .scan_method = WIFI_ALL_CHANNEL_SCAN,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_start());

    // The default modem sleep parks the radio between beacons and adds tens of
    // milliseconds to every packet. Latency is the point of this project.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    return true;
}

#else
#error "Select either CONFIG_IPUSB_NET_ETH or CONFIG_IPUSB_NET_WIFI"
#endif
