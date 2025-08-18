#include "udp_server.h"
#include "esp_log.h"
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

	while (1)
	{
		char rx_buffer[1024];
		struct sockaddr_storage sourceAddr;
		socklen_t socklen = sizeof(sourceAddr);
		int len = recvfrom(server_sock, rx_buffer, sizeof(rx_buffer) - 1, 0, (struct sockaddr *)&sourceAddr, &socklen);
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
	xTaskCreate(udp_task_fn, "udp_server", 4096, NULL, tskIDLE_PRIORITY + 5, &udp_task);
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
