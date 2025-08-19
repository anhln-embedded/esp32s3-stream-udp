#include "udp_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "netdb.h"
#include "string.h"
#include "sys/socket.h"

static const char *TAG = "udp_server";
static TaskHandle_t udp_task = NULL;
static int server_sock = -1;

#define UDP_PORT 1234

static void udp_task_fn(void *arg)
{
	ESP_LOGI(TAG, "udp_task_fn entry (task started)");
	ESP_LOGI(TAG, "UDP server listening on port %d", UDP_PORT);
	struct sockaddr_in6 destAddr;
	destAddr.sin6_family = AF_INET6;
	destAddr.sin6_port = htons(UDP_PORT);
	destAddr.sin6_addr = in6addr_any;

	server_sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_IP);
	if (server_sock < 0)
	{
		ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
		vTaskDelete(NULL);
		return;
	}

	int err = bind(server_sock, (struct sockaddr *)&destAddr, sizeof(destAddr));
	if (err < 0)
	{
		ESP_LOGE(TAG, "Socket unable to bind: errno %d", errno);
		close(server_sock);
		server_sock = -1;
		vTaskDelete(NULL);
		return;
	}

	ESP_LOGI(TAG, "UDP server listening on port %d", UDP_PORT);

	/* Allocate a receive buffer in SPIRAM to avoid large stack usage which causes
	   FreeRTOS stack overflow on devices with constrained internal RAM. */
	const size_t RX_BUF_SIZE = 1400;
	uint8_t *rx_buffer = heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
	if (rx_buffer == NULL)
	{
		ESP_LOGE(TAG, "Failed to allocate PSRAM receive buffer (%u bytes)", (unsigned)RX_BUF_SIZE);
		close(server_sock);
		server_sock = -1;
		vTaskDelete(NULL);
		return;
	}

	/* addr_str is static to avoid using stack for this buffer */
	static char addr_str[128];

	while (1)
	{
		struct sockaddr_storage sourceAddr;
		socklen_t socklen = sizeof(sourceAddr);
		int len = recvfrom(server_sock, rx_buffer, RX_BUF_SIZE - 1, 0, (struct sockaddr *)&sourceAddr, &socklen);
		if (len < 0)
		{
			ESP_LOGE(TAG, "recvfrom failed: errno %d", errno);
			break;
		}
		rx_buffer[len] = 0; // null terminate

		// log source
		char addr_str[128];
		if (sourceAddr.ss_family == AF_INET)
		{
			struct sockaddr_in *sa = (struct sockaddr_in *)&sourceAddr;
			inet_ntop(AF_INET, &sa->sin_addr, addr_str, sizeof(addr_str));
			ESP_LOGI(TAG, "Received %d bytes from %s:%d -> %s", len, addr_str, ntohs(sa->sin_port), rx_buffer);
		}
		else if (sourceAddr.ss_family == AF_INET6)
		{
			struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)&sourceAddr;
			inet_ntop(AF_INET6, &sa6->sin6_addr, addr_str, sizeof(addr_str));
			ESP_LOGI(TAG, "Received %d bytes from [%s]:%d -> %s", len, addr_str, ntohs(sa6->sin6_port), rx_buffer);
		}

		// send ACK
		const char *ack = "ACK";
		int sent = sendto(server_sock, ack, strlen(ack), 0, (struct sockaddr *)&sourceAddr, socklen);
		if (sent < 0)
		{
			ESP_LOGE(TAG, "Error occurred during sending: errno %d", errno);
			break;
		}
	}
	if (rx_buffer)
	{
		heap_caps_free(rx_buffer);
	}
	if (server_sock != -1)
	{
		close(server_sock);
		server_sock = -1;
	}
	vTaskDelete(NULL);
}

void start_udp_server(void)
{
	if (udp_task != NULL)
		return; // already running
	size_t free_before = esp_get_free_heap_size();
	size_t free_internal_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
	ESP_LOGI(TAG, "free heap before creating udp task: total=%u internal=%u", (unsigned)free_before, (unsigned)free_internal_before);

	const uint32_t udp_task_stack = 4096; /* smaller stack to reduce internal RAM requirement */
	BaseType_t r = xTaskCreate(udp_task_fn, "udp_server", udp_task_stack, NULL, tskIDLE_PRIORITY + 4, &udp_task);
	if (r != pdPASS)
	{
		ESP_LOGE(TAG, "Failed to create udp task (xTaskCreate returned %d)", r);
		udp_task = NULL;
	}
	else
	{
		ESP_LOGI(TAG, "UDP server task created (stack=%u), waiting for it to initialize (port %d)", (unsigned)udp_task_stack, UDP_PORT);
		size_t free_after = esp_get_free_heap_size();
		size_t free_internal_after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
		ESP_LOGI(TAG, "free heap after creating udp task: total=%u internal=%u", (unsigned)free_after, (unsigned)free_internal_after);
	}
}

void stop_udp_server(void)
{
	if (server_sock != -1)
	{
		shutdown(server_sock, SHUT_RDWR);
		close(server_sock);
		server_sock = -1;
	}
	if (udp_task)
	{
		vTaskDelete(udp_task);
		udp_task = NULL;
	}
}
