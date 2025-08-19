#include "esp32_s3_szp.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "udp_server.h"
#include <stdio.h>

// #define WIFI_SSID "han_lap_2G"
// #define WIFI_PASS "12345678"

#define WIFI_SSID "Tang 4."
#define WIFI_PASS "0342349948"

#define WIFI_MAXIMUM_RETRY 5
#define UDP_PORT 1234

const char *TAG = "main";

static int wifi_retry_count = 0;
static bool udp_server_started = false;

static void event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
void wifi_init_sta(void);

void app_main(void)
{
	esp_err_t ret = nvs_flash_init();
	if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
	{
		ESP_ERROR_CHECK(nvs_flash_erase());
		ret = nvs_flash_init();
	}
	bsp_i2c_init();                       // I2C初始化
	pca9557_init();                       // IO扩展芯片初始化
	bsp_lcd_init();                       // 液晶屏初始化
	vTaskDelay(500 / portTICK_PERIOD_MS); // 延时500毫秒
	bsp_camera_init();                    // 摄像头初始化
	// app_camera_lcd();                     // 让摄像头画面显示到LCD上
	vTaskDelay(500 / portTICK_PERIOD_MS); // 延时500毫秒
	wifi_init_sta();
}

static void event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
	if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
	{
		esp_wifi_connect();
	}
	else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
	{
		if (wifi_retry_count < WIFI_MAXIMUM_RETRY)
		{
			esp_wifi_connect();
			wifi_retry_count++;
			ESP_LOGI(TAG, "retry to connect to the AP (attempt %d/%d)", wifi_retry_count, WIFI_MAXIMUM_RETRY);
		}
		else
		{
			ESP_LOGE(TAG, "WiFi connection failed after %d attempts", WIFI_MAXIMUM_RETRY);
		}

		/* Stop UDP server when WiFi disconnects to free resources */
		if (udp_server_started)
		{
			stop_udp_server();
			udp_server_started = false;
		}
	}
	else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
	{

		ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
		ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
		wifi_retry_count = 0;

		/* Log current heap situation right after getting an IP address */
		size_t free_total = esp_get_free_heap_size();
		size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
		size_t free_spiram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
		ESP_LOGI(TAG, "heap after IP: total=%u internal=%u spiram=%u", (unsigned)free_total, (unsigned)free_internal, (unsigned)free_spiram);

		/* Start UDP server when we have IP */
		if (!udp_server_started)
		{
			start_udp_server();
			udp_server_started = true;
			ESP_LOGI(TAG, "UDP video streaming will be available on port %d", UDP_PORT);
		}
	}
}

// WiFi initialization
void wifi_init_sta(void)
{
	ESP_ERROR_CHECK(esp_netif_init());
	ESP_ERROR_CHECK(esp_event_loop_create_default());
	esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();

	wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
	/* Reduce Wi‑Fi buffer usage to save RAM and reduce contention with PSRAM/DMA
	 * Tune these values if you see throughput/regressions. */
	cfg.static_rx_buf_num = 2;  // default often ~4
	cfg.dynamic_rx_buf_num = 8; // default often >=16
	cfg.static_tx_buf_num = 4;  // default often >=8
	cfg.tx_buf_type = 0;

	esp_err_t ret = esp_wifi_init(&cfg);
	if (ret != ESP_OK)
	{
		ESP_LOGE(TAG, "WiFi init failed: %s", esp_err_to_name(ret));
		return;
	}

	esp_event_handler_instance_t instance_any_id;
	esp_event_handler_instance_t instance_got_ip;
	ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &instance_any_id));
	ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, &instance_got_ip));

	wifi_config_t wifi_config = {
	    .sta =
	        {
	            .ssid = WIFI_SSID,
	            .password = WIFI_PASS,
	            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
	        },
	};
	ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
	ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

	// Enable DHCP client after WiFi config
	ESP_LOGI(TAG, "Starting DHCP client...");
	esp_err_t dhcp_ret = esp_netif_dhcpc_start(sta_netif);
	if (dhcp_ret == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED)
	{
		ESP_LOGI(TAG, "DHCP client already started");
	}
	else if (dhcp_ret != ESP_OK)
	{
		ESP_LOGE(TAG, "DHCP client start failed: %s", esp_err_to_name(dhcp_ret));
	}
	else
	{
		ESP_LOGI(TAG, "DHCP client started successfully");
	}

	ESP_ERROR_CHECK(esp_wifi_start());

	ESP_LOGI(TAG, "wifi_init_sta finished. Waiting for IP...");

	/* Try enable Wi‑Fi power save to reduce radio/DMA load (may reduce throughput). */
	esp_err_t ps_ret = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
	if (ps_ret != ESP_OK)
	{
		ESP_LOGW(TAG, "esp_wifi_set_ps returned %s", esp_err_to_name(ps_ret));
	}
}
