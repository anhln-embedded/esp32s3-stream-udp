#include "udp_server.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "img_converters.h"
#include "netdb.h"
#include "string.h"
#include "sys/socket.h"
#include <arpa/inet.h>
#include <mbedtls/base64.h>
#include <stdbool.h>


static const char *TAG = "udp_server";
static TaskHandle_t udp_task = NULL;
static TaskHandle_t stream_task = NULL;
static int server_sock = -1;
static uint32_t frame_id = 0;
static bool sensor_supports_jpeg = false;

#define UDP_PORT 1234

typedef struct
{
	struct sockaddr_storage addr;
	socklen_t addr_len;
} stream_client_t;

static void stream_task_fn(void *arg)
{
	stream_client_t client;
	if (arg)
	{
		stream_client_t *p = (stream_client_t *)arg;
		memcpy(&client, p, sizeof(client));
		heap_caps_free(p);
	}
	else
	{
		vTaskDelete(NULL);
		return;
	}

	const size_t RX_BUF_SIZE = 1472; /* increased to fit larger MTU, fewer chunks */
	ESP_LOGI(TAG, "stream_task_fn started for client (will stream frames)");

	/* Encoder worker: queue holds camera_fb_t* pointers. Producer enqueues fb for encoding. */
	QueueHandle_t enc_q = xQueueCreate(2, sizeof(camera_fb_t *));
	if (!enc_q)
	{
		ESP_LOGW(TAG, "stream: failed to create encoder queue, continuing without offload");
	}

	typedef struct
	{
		stream_client_t client;
		QueueHandle_t q;
	} encoder_params_t;

	// encoder task - lower priority; converts frames to JPEG and sends
	void encoder_task_fn(void *parm)
	{
		encoder_params_t *p = (encoder_params_t *)parm;
		stream_client_t client_local = p->client;
		QueueHandle_t q_local = p->q;
		heap_caps_free(p);

		while (1)
		{
			camera_fb_t *fb_enc = NULL;
			if (xQueueReceive(q_local, &fb_enc, portMAX_DELAY) == pdTRUE)
			{
				if (!fb_enc)
					continue;

				uint8_t *jpg_buf = NULL;
				size_t jpg_len = 0;
				bool converted = false;

				if (fb_enc->format == PIXFORMAT_JPEG)
				{
					jpg_buf = fb_enc->buf;
					jpg_len = fb_enc->len;
				}
				else
				{
					if (!frame2jpg(fb_enc, 30, &jpg_buf, &jpg_len))
					{
						ESP_LOGE(TAG, "encoder: frame2jpg failed");
						jpg_buf = NULL;
						jpg_len = 0;
					}
					else
					{
						converted = true;
					}
				}

				if (jpg_buf && jpg_len > 0)
				{
					const size_t HDR_SZ = 8;
					const size_t CHUNK_PAYLOAD = RX_BUF_SIZE - HDR_SZ;
					uint16_t total_chunks = (jpg_len + CHUNK_PAYLOAD - 1) / CHUNK_PAYLOAD;

					uint8_t *pkt = heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
					if (pkt)
					{
						size_t offset = 0;
						for (uint16_t ci = 0; ci < total_chunks; ++ci)
						{
							size_t this_len = jpg_len - offset;
							if (this_len > CHUNK_PAYLOAD)
								this_len = CHUNK_PAYLOAD;

							uint32_t net_fid = htonl(frame_id);
							uint16_t net_total = htons(total_chunks);
							uint16_t net_idx = htons(ci);

							memcpy(pkt, &net_fid, 4);
							memcpy(pkt + 4, &net_total, 2);
							memcpy(pkt + 6, &net_idx, 2);
							memcpy(pkt + HDR_SZ, jpg_buf + offset, this_len);

							ssize_t sent = sendto(server_sock, pkt, HDR_SZ + this_len, 0, (struct sockaddr *)&client_local.addr, client_local.addr_len);
							if (sent < 0)
							{
								ESP_LOGE(TAG, "encoder: sendto failed chunk %u: errno %d", (unsigned)ci, errno);
								break;
							}
							offset += this_len;
							taskYIELD();
						}
						frame_id++;
						heap_caps_free(pkt);
					}
				}

				if (converted && jpg_buf)
					heap_caps_free(jpg_buf);
				esp_camera_fb_return(fb_enc);
			}
		}

		vTaskDelete(NULL);
	}

	// create encoder task params
	encoder_params_t *enc_params = NULL;
	if (enc_q)
	{
		enc_params = heap_caps_malloc(sizeof(encoder_params_t), MALLOC_CAP_8BIT);
		if (enc_params)
		{
			memcpy(&enc_params->client, &client, sizeof(client));
			enc_params->q = enc_q;
			BaseType_t r = xTaskCreate(encoder_task_fn, "encoder", 8192, enc_params, tskIDLE_PRIORITY + 2, NULL);
			if (r != pdPASS)
			{
				ESP_LOGE(TAG, "stream: failed to create encoder task");
				heap_caps_free(enc_params);
				vQueueDelete(enc_q);
				enc_q = NULL;
			}
		}
		else
		{
			vQueueDelete(enc_q);
			enc_q = NULL;
		}
	}

	while (1)
	{
		camera_fb_t *fb = NULL;
		// const int max_attempts = 3;
		// int attempt = 0;
		// while (attempt < max_attempts)
		// {
		// 	fb = esp_camera_fb_get();
		// 	if (fb)
		// 		break;
		// 	taskYIELD();
		// 	attempt++;
		// }
		fb = esp_camera_fb_get();
		if (!fb)
		{
			ESP_LOGW(TAG, "stream: failed to get frame, skipping");
			vTaskDelay(pdMS_TO_TICKS(200));
			continue;
		}

		/* Quick sanity check: ensure FB size matches expected for raw formats. If mismatch,
		   skip to avoid convert_line_format errors and wasted CPU. */
		if (fb->format != PIXFORMAT_JPEG)
		{
			int bpp = 0;
			if (fb->format == PIXFORMAT_RGB565 || fb->format == PIXFORMAT_YUV422)
				bpp = 2;
			else if (fb->format == PIXFORMAT_RGB888)
				bpp = 3;
			else if (fb->format == PIXFORMAT_GRAYSCALE || fb->format == PIXFORMAT_RAW)
				bpp = 1;
			if (bpp > 0)
			{
				size_t expected = (size_t)fb->width * (size_t)fb->height * (size_t)bpp;
				if (expected != fb->len)
				{
					ESP_LOGW(TAG, "stream: FB-SIZE mismatch: expected=%u len=%u fmt=%d w=%d h=%d, skipping", (unsigned)expected, (unsigned)fb->len, fb->format,
					         fb->width, fb->height);
					esp_camera_fb_return(fb);
					vTaskDelay(pdMS_TO_TICKS(5));
					continue;
				}
			}
		}

		uint8_t *jpg_buf = NULL;
		size_t jpg_len = 0;
		bool converted = false;

		if (fb->format == PIXFORMAT_JPEG)
		{
			jpg_buf = fb->buf;
			jpg_len = fb->len;
		}
		else if (enc_q)
		{
			/* try to offload encoding; if queue full, drop this frame */
			if (xQueueSend(enc_q, &fb, 0) != pdTRUE)
			{
				esp_camera_fb_return(fb);
				taskYIELD();
				continue;
			}
			/* producer must not return fb on success; encoder will return it */
			continue; /* continue producer loop; encoder will handle sending */
		}
		else
		{
			/* throttle conversion interval (ms) when sensor not native JPEG */
			const uint32_t conv_interval_ms = 200; // at most one conversion every 200ms
			uint32_t last_conv_time_ms = 0;
			uint32_t now_ms = esp_log_timestamp();
			if (!sensor_supports_jpeg && (now_ms - last_conv_time_ms) < conv_interval_ms)
			{
				/* skip conversion this time */
				esp_camera_fb_return(fb);
				taskYIELD();
				continue;
			}

			uint32_t t0 = esp_log_timestamp();
			if (!frame2jpg(fb, 30, &jpg_buf, &jpg_len))
			{
				ESP_LOGE(TAG, "stream: frame2jpg failed");
				jpg_buf = NULL;
				jpg_len = 0;
			}
			else
			{
				converted = true; // allocated by frame2jpg
			}
			uint32_t t1 = esp_log_timestamp();
			uint32_t took_ms = (t1 - t0);
			last_conv_time_ms = now_ms;

			if (took_ms > 150)
			{
				if (converted && jpg_buf)
					heap_caps_free(jpg_buf);
				esp_camera_fb_return(fb);
				vTaskDelay(pdMS_TO_TICKS(10));
				continue;
			}
		}

		if (jpg_buf && jpg_len > 0)
		{
			const size_t HDR_SZ = 8; // 4 bytes frame_id, 2 bytes total_chunks, 2 bytes chunk_idx
			const size_t CHUNK_PAYLOAD = RX_BUF_SIZE - HDR_SZ;
			uint16_t total_chunks = (jpg_len + CHUNK_PAYLOAD - 1) / CHUNK_PAYLOAD;

			uint8_t *pkt = heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
			if (!pkt)
			{
				ESP_LOGE(TAG, "stream: failed to alloc packet buffer");
			}
			else
			{
				size_t offset = 0;
				for (uint16_t ci = 0; ci < total_chunks; ++ci)
				{
					size_t this_len = jpg_len - offset;
					if (this_len > CHUNK_PAYLOAD)
						this_len = CHUNK_PAYLOAD;

					uint32_t net_fid = htonl(frame_id);
					uint16_t net_total = htons(total_chunks);
					uint16_t net_idx = htons(ci);

					memcpy(pkt, &net_fid, 4);
					memcpy(pkt + 4, &net_total, 2);
					memcpy(pkt + 6, &net_idx, 2);
					memcpy(pkt + HDR_SZ, jpg_buf + offset, this_len);

					ssize_t sent = sendto(server_sock, pkt, HDR_SZ + this_len, 0, (struct sockaddr *)&client.addr, client.addr_len);
					if (sent < 0)
					{
						ESP_LOGE(TAG, "stream: sendto failed chunk %u: errno %d", (unsigned)ci, errno);
						break;
					}

					offset += this_len;
					/* yield instead of sleeping to keep latency low and allow scheduler to run other tasks */
					taskYIELD();
				}

				frame_id++;
				heap_caps_free(pkt);
			}
		}

		if (converted && jpg_buf)
			heap_caps_free(jpg_buf);

		esp_camera_fb_return(fb);

		// yield to allow other tasks to run; keeps frame cadence high
		taskYIELD();
	}

	vTaskDelete(NULL);
}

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

		if (strcmp((char *)rx_buffer, "GET") == 0)
		{

			camera_fb_t *fb = NULL;
			const int max_attempts = 5;
			int attempt = 0;
			while (attempt < max_attempts)
			{

				fb = esp_camera_fb_get();

				if (fb)
					break;

				ESP_LOGW(TAG, "esp_camera_fb_get returned NULL, retry %d/%d", attempt + 1, max_attempts);
				vTaskDelay(pdMS_TO_TICKS(200));
				attempt++;
			}

			if (!fb)
			{
				ESP_LOGE(TAG, "Failed to get camera frame after %d attempts", max_attempts);
			}
			else
			{
				uint8_t *jpg_buf = NULL;
				size_t jpg_len = 0;
				bool converted = false;

				if (fb->format == PIXFORMAT_JPEG)
				{
					jpg_buf = fb->buf;
					jpg_len = fb->len;
				}
				else
				{
					if (!frame2jpg(fb, 80, &jpg_buf, &jpg_len))
					{
						ESP_LOGE(TAG, "frame2jpg failed");
						jpg_buf = NULL;
						jpg_len = 0;
					}
					else
					{
						converted = true; // jpg_buf allocated by frame2jpg
					}
				}

				if (jpg_buf && jpg_len > 0)
				{
					// base64 encode
					size_t b64_max = ((jpg_len + 2) / 3) * 4 + 4;
					uint8_t *b64 = heap_caps_malloc(b64_max, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
					if (b64)
					{
						size_t out_len = 0;
						int rc = mbedtls_base64_encode(b64, b64_max, &out_len, jpg_buf, jpg_len);
						if (rc == 0 && out_len > 0)
						{
							/* send raw JPEG bytes (avoid base64 expansion); b64 currently holds the raw jpg when not using base64
							   but we already have jpg_buf/jpg_len -- use those to send raw binary */
							const size_t HDR_SZ = 8;
							const size_t CHUNK_PAYLOAD = RX_BUF_SIZE - HDR_SZ;
							uint16_t total_chunks = (jpg_len + CHUNK_PAYLOAD - 1) / CHUNK_PAYLOAD;

							ESP_LOGI(TAG, "Sending JPEG %u bytes in %u chunks", (unsigned)jpg_len, (unsigned)total_chunks);

							uint8_t *pkt = heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
							if (!pkt)
							{
								ESP_LOGE(TAG, "Failed to allocate packet buffer for GET response");
							}
							else
							{
								size_t offset = 0;
								for (uint16_t ci = 0; ci < total_chunks; ++ci)
								{
									size_t this_len = jpg_len - offset;
									if (this_len > CHUNK_PAYLOAD)
										this_len = CHUNK_PAYLOAD;

									uint32_t net_fid = htonl(frame_id);
									uint16_t net_total = htons(total_chunks);
									uint16_t net_idx = htons(ci);

									memcpy(pkt, &net_fid, 4);
									memcpy(pkt + 4, &net_total, 2);
									memcpy(pkt + 6, &net_idx, 2);
									memcpy(pkt + HDR_SZ, jpg_buf + offset, this_len);

									ssize_t sent = sendto(server_sock, pkt, HDR_SZ + this_len, 0, (struct sockaddr *)&sourceAddr, socklen);
									if (sent < 0)
									{
										ESP_LOGE(TAG, "sendto failed chunk %u: errno %d", (unsigned)ci, errno);
										break;
									}

									offset += this_len;
									vTaskDelay(pdMS_TO_TICKS(1));
								}

								heap_caps_free(pkt);
							}

							frame_id++;
						}
						else
						{
							ESP_LOGE(TAG, "mbedtls_base64_encode failed rc=%d", rc);
						}

						heap_caps_free(b64);
					}
					else
					{
						ESP_LOGE(TAG, "Failed to allocate base64 buffer (%u)", (unsigned)b64_max);
					}
				}

				if (converted && jpg_buf)
					heap_caps_free(jpg_buf);

				esp_camera_fb_return(fb);
			}
		}
		else if (strcmp((char *)rx_buffer, "START") == 0)
		{
			if (stream_task != NULL)
			{
				ESP_LOGI(TAG, "stream already running");
			}
			else
			{
				stream_client_t *sc = (stream_client_t *)heap_caps_malloc(sizeof(stream_client_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
				if (sc)
				{
					memcpy(&sc->addr, &sourceAddr, sizeof(sourceAddr));
					sc->addr_len = socklen;
					BaseType_t r = xTaskCreate(stream_task_fn, "udp_stream", 8192, sc, tskIDLE_PRIORITY + 4, &stream_task);
					if (r != pdPASS)
					{
						ESP_LOGE(TAG, "Failed to create stream task");
						heap_caps_free(sc);
						stream_task = NULL;
					}
					else
					{
						ESP_LOGI(TAG, "stream task created");
					}
				}
				else
				{
					ESP_LOGE(TAG, "Failed to allocate stream client structure");
				}
			}
		}
		else if (strcmp((char *)rx_buffer, "STOP") == 0)
		{
			if (stream_task != NULL)
			{
				vTaskDelete(stream_task);
				stream_task = NULL;
				ESP_LOGI(TAG, "stream stopped");
			}
			else
			{
				ESP_LOGI(TAG, "no stream to stop");
			}
		}
		else
		{
			// send ACK
			const char *ack = "ACK";
			int sent = sendto(server_sock, ack, strlen(ack), 0, (struct sockaddr *)&sourceAddr, socklen);
			if (sent < 0)
			{
				ESP_LOGE(TAG, "Error occurred during sending: errno %d", errno);
				break;
			}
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
