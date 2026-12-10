#include <stdio.h>
#include <string.h>

#include "compiler.h"
#include "kernel/os/os.h"
#include "driver/chip/hal_gpio.h"
#include "driver/chip/hal_prcm.h"
#include "driver/chip/hal_wdg.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/debug.h"

#include "xf16cam_board.h"
#include "xf16cam_config.h"
#include "xf16cam_net.h"
#include "xf16cam_storage.h"

/* Cambia questo nome con il tuo canale segreto creato nell'app ntfy */
#define XF16CAM_NTFY_HOST            "ntfy.sh"
#define XF16CAM_NTFY_PORT            "443"
#define XF16CAM_NTFY_TOPIC           "citofono_valerio_893412"

#define XF16CAM_LED_PORT             GPIO_PORT_B
#define XF16CAM_LED_PIN              GPIO_PIN_3
#define XF16CAM_LAMP_PORT            GPIO_PORT_A
#define XF16CAM_LAMP_PIN             GPIO_PIN_12
#define XF16CAM_MODE_BUTTON_PORT     GPIO_PORT_A
#define XF16CAM_MODE_BUTTON_PIN      GPIO_PIN_14
#define XF16CAM_RESET_BUTTON_PORT    GPIO_PORT_A
#define XF16CAM_RESET_BUTTON_PIN     GPIO_PIN_22
#define XF16CAM_BUTTON_POLL_MS       (50)
#define XF16CAM_BUTTON_DEBOUNCE_MS   (100)
#define XF16CAM_BELL_COOLDOWN_MS     (4000)
#define XF16CAM_RESET_HOLD_MS        (3000)
#define XF16CAM_BOARD_STACK_SIZE     (1024)
#define XF16CAM_NOTIFY_STACK_SIZE    (6 * 1024)

static OS_Thread_t g_board_thread;
static OS_Thread_t g_notify_thread;
static volatile int g_board_ready;
static volatile int g_board_sleeping;
static volatile int g_notify_pending;
static volatile unsigned int g_lamp_pulse_ms;
void xf16cam_board_set_lamp(int on)
{
	g_lamp_pulse_ms = 0;
	HAL_GPIO_WritePin(XF16CAM_LAMP_PORT, XF16CAM_LAMP_PIN,
	                  on ? GPIO_PIN_HIGH : GPIO_PIN_LOW);
}

void xf16cam_board_pulse_lamp(void)
{
	g_lamp_pulse_ms = 1000;
	HAL_GPIO_WritePin(XF16CAM_LAMP_PORT, XF16CAM_LAMP_PIN, GPIO_PIN_HIGH);
}

int xf16cam_board_mode_button_pressed(void)
{
	return HAL_GPIO_ReadPin(XF16CAM_MODE_BUTTON_PORT,
	                        XF16CAM_MODE_BUTTON_PIN) == GPIO_PIN_LOW;
}

int xf16cam_board_reset_button_pressed(void)
{
	return HAL_GPIO_ReadPin(XF16CAM_RESET_BUTTON_PORT,
	                        XF16CAM_RESET_BUTTON_PIN) == GPIO_PIN_HIGH;
}

static void xf16cam_board_reboot(void)
{
	if (xf16cam_update_begin() != 0) {
		printf("xf16cam reboot deferred: firmware update is active\n");
		return;
	}
	if (xf16cam_storage_unmount() != 0)
		printf("xf16cam board: SD eject failed before reboot\n");
	OS_MSleep(250);
	HAL_PRCM_SetCPUABootFlag(PRCM_CPUA_BOOT_FROM_COLD_RESET);
	HAL_WDG_Reboot();
}
__xip_text
static void xf16cam_mbedtls_dbg(void *ctx, int level, const char *file, int line, const char *str)
{
	(void)ctx;
	(void)level;
	printf("tls[%s:%d]: %s", file, line, str);
}
__xip_text
static void xf16cam_ntfy_send(void)
{
	static const char msg[] = "Qualcuno ha suonato al citofono!";
	mbedtls_net_context server_fd;
	mbedtls_entropy_context entropy;
	mbedtls_ctr_drbg_context ctr_drbg;
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	char req[320];
	char resp[128];
	int req_len;
	int written = 0;
	int ret;

	if (xf16cam_net_mode() != XF16CAM_WIFI_STA) {
		printf("xf16cam ntfy: skipped (AP mode)\n");
		return;
	}

	mbedtls_net_init(&server_fd);
	mbedtls_ssl_init(&ssl);
	mbedtls_ssl_config_init(&conf);
	mbedtls_ctr_drbg_init(&ctr_drbg);
	mbedtls_entropy_init(&entropy);

	printf("xf16cam ntfy: connecting to %s...\n", XF16CAM_NTFY_HOST);
	ret = mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy,
	                            (const unsigned char *)"xf16cam", 7);
	if (ret != 0) {
		printf("xf16cam ntfy: drbg_seed err=-0x%x\n", -ret);
		goto cleanup;
	}
	ret = mbedtls_net_connect(&server_fd, XF16CAM_NTFY_HOST,
	                          XF16CAM_NTFY_PORT, MBEDTLS_NET_PROTO_TCP);
	if (ret != 0) {
		printf("xf16cam ntfy: net_connect err=-0x%x\n", -ret);
		goto cleanup;
	}
	ret = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
	                                  MBEDTLS_SSL_TRANSPORT_STREAM,
	                                  MBEDTLS_SSL_PRESET_DEFAULT);
	if (ret != 0) {
		printf("xf16cam ntfy: ssl_config err=-0x%x\n", -ret);
		goto cleanup;
	}
	mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
	mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &ctr_drbg);
	mbedtls_ssl_conf_read_timeout(&conf, 5000);
	mbedtls_debug_set_threshold(0);
	mbedtls_ssl_conf_dbg(&conf, xf16cam_mbedtls_dbg, NULL);
	static const mbedtls_ecp_group_id curves[] = {
		MBEDTLS_ECP_DP_SECP256R1,
		MBEDTLS_ECP_DP_SECP384R1,
		MBEDTLS_ECP_DP_NONE
	};
	mbedtls_ssl_conf_curves(&conf, curves);

	ret = mbedtls_ssl_setup(&ssl, &conf);
	if (ret != 0) {
		printf("xf16cam ntfy: ssl_setup err=-0x%x\n", -ret);
		goto cleanup;
	}
	ret = mbedtls_ssl_set_hostname(&ssl, XF16CAM_NTFY_HOST);
	if (ret != 0) {
		printf("xf16cam ntfy: set_hostname err=-0x%x\n", -ret);
		goto cleanup;
	}
	mbedtls_ssl_set_bio(&ssl, &server_fd, mbedtls_net_send,
	                    mbedtls_net_recv, mbedtls_net_recv_timeout);

	while ((ret = mbedtls_ssl_handshake(&ssl)) != 0) {
		if (ret != MBEDTLS_ERR_SSL_WANT_READ &&
		    ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
			printf("xf16cam ntfy: handshake err=-0x%x\n", -ret);
			goto cleanup;
		}
	}

	req_len = snprintf(req, sizeof(req),
	                   "POST /%s HTTP/1.1\r\n"
	                   "Host: %s\r\n"
	                   "Title: Citofono\r\n"
	                   "Priority: 5\r\n"
	                   "Tags: bell\r\n"
	                   "Content-Type: text/plain\r\n"
	                   "Content-Length: %u\r\n"
	                   "Connection: close\r\n\r\n%s",
	                   XF16CAM_NTFY_TOPIC, XF16CAM_NTFY_HOST,
	                   (unsigned int)(sizeof(msg) - 1), msg);
	if (req_len <= 0 || req_len >= (int)sizeof(req)) {
		printf("xf16cam ntfy: request too long\n");
		goto cleanup;
	}

	while (written < req_len) {
		ret = mbedtls_ssl_write(&ssl, (const unsigned char *)req + written,
		                        (size_t)(req_len - written));
		if (ret > 0) {
			written += ret;
		} else if (ret != MBEDTLS_ERR_SSL_WANT_READ &&
		           ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
			printf("xf16cam ntfy: ssl_write err=-0x%x\n", -ret);
			goto cleanup;
		}
	}

	ret = mbedtls_ssl_read(&ssl, (unsigned char *)resp, sizeof(resp) - 1);
	if (ret > 0) {
		char *nl;
		resp[ret] = '\0';
		nl = strpbrk(resp, "\r\n");
		if (nl)
			*nl = '\0';
		printf("xf16cam ntfy: %s\n", resp);
	} else {
		printf("xf16cam ntfy: sent (no response %d)\n", ret);
	}
	mbedtls_ssl_close_notify(&ssl);

cleanup:
	mbedtls_net_free(&server_fd);
	mbedtls_ssl_free(&ssl);
	mbedtls_ssl_config_free(&conf);
	mbedtls_ctr_drbg_free(&ctr_drbg);
	mbedtls_entropy_free(&entropy);
}

static void xf16cam_notify_task(void *arg)
{
	(void)arg;
	while (1) {
		if (g_notify_pending) {
			g_notify_pending = 0;
			xf16cam_ntfy_send();
		}
		OS_MSleep(50);
	}
}

static void xf16cam_board_task(void *arg)
{
	unsigned int mode_held_ms = 0;
	unsigned int reset_held_ms = 0;
	unsigned int cooldown_ms = 0;
	unsigned int blink_ms = 0;
	int mode_handled = 0;
	int reset_handled = 0;
	int led = 0;

	(void)arg;
	while (1) {
		int mode_pressed = xf16cam_board_mode_button_pressed();
		int reset_pressed = xf16cam_board_reset_button_pressed();

		if (g_board_sleeping) {
			if (led) {
				led = 0;
				HAL_GPIO_WritePin(XF16CAM_LED_PORT, XF16CAM_LED_PIN, GPIO_PIN_LOW);
			}
			OS_MSleep(XF16CAM_BUTTON_POLL_MS);
			continue;
		}
		if (!g_board_ready) {
			blink_ms += XF16CAM_BUTTON_POLL_MS;
			if (blink_ms >= 250) {
				blink_ms = 0;
				led = !led;
				HAL_GPIO_WritePin(XF16CAM_LED_PORT, XF16CAM_LED_PIN,
				                  led ? GPIO_PIN_HIGH : GPIO_PIN_LOW);
			}
		} else if (!led) {
			led = 1;
			HAL_GPIO_WritePin(XF16CAM_LED_PORT, XF16CAM_LED_PIN, GPIO_PIN_HIGH);
		}
		if (!g_board_ready) {
			mode_held_ms = 0;
			reset_held_ms = 0;
			OS_MSleep(XF16CAM_BUTTON_POLL_MS);
			continue;
		}

		if (cooldown_ms > 0) {
			cooldown_ms = cooldown_ms >= XF16CAM_BUTTON_POLL_MS ?
			              cooldown_ms - XF16CAM_BUTTON_POLL_MS : 0;
		}
		if (g_lamp_pulse_ms > 0) {
			if (g_lamp_pulse_ms <= XF16CAM_BUTTON_POLL_MS) {
				g_lamp_pulse_ms = 0;
				HAL_GPIO_WritePin(XF16CAM_LAMP_PORT, XF16CAM_LAMP_PIN, GPIO_PIN_LOW);
			} else {
				g_lamp_pulse_ms -= XF16CAM_BUTTON_POLL_MS;
			}
		}

		if (mode_pressed) {
			mode_held_ms += XF16CAM_BUTTON_POLL_MS;
			if (!mode_handled && cooldown_ms == 0 &&
			    mode_held_ms >= XF16CAM_BUTTON_DEBOUNCE_MS) {
				mode_handled = 1;
				cooldown_ms = XF16CAM_BELL_COOLDOWN_MS;
				printf("xf16cam PA14: doorbell pressed!\n");
				g_notify_pending = 1;
			}
		} else {
			mode_held_ms = 0;
			mode_handled = 0;
		}

		if (reset_pressed) {
			reset_held_ms += XF16CAM_BUTTON_POLL_MS;
			if (!reset_handled && reset_held_ms >= XF16CAM_RESET_HOLD_MS) {
				reset_handled = 1;
				printf("xf16cam PA22: restoring setup AP\n");
				if (xf16cam_config_save_ap() == 0)
					xf16cam_board_reboot();
			}
		} else {
			reset_held_ms = 0;
			reset_handled = 0;
		}

		OS_MSleep(XF16CAM_BUTTON_POLL_MS);
	}
}

int xf16cam_board_init(void)
{
	GPIO_InitParam mode_input = {
		.mode = GPIOx_Pn_F0_INPUT,
		.driving = GPIO_DRIVING_LEVEL_1,
		.pull = GPIO_PULL_UP,
	};
	GPIO_InitParam reset_input = {
		.mode = GPIOx_Pn_F0_INPUT,
		.driving = GPIO_DRIVING_LEVEL_1,
		.pull = GPIO_PULL_DOWN,
	};
	GPIO_InitParam output = {
		.mode = GPIOx_Pn_F1_OUTPUT,
		.driving = GPIO_DRIVING_LEVEL_1,
		.pull = GPIO_PULL_NONE,
	};

	HAL_GPIO_Init(XF16CAM_MODE_BUTTON_PORT, XF16CAM_MODE_BUTTON_PIN, &mode_input);
	HAL_GPIO_Init(XF16CAM_RESET_BUTTON_PORT, XF16CAM_RESET_BUTTON_PIN, &reset_input);
	HAL_GPIO_Init(XF16CAM_LED_PORT, XF16CAM_LED_PIN, &output);
	HAL_GPIO_WritePin(XF16CAM_LED_PORT, XF16CAM_LED_PIN, GPIO_PIN_LOW);
	HAL_GPIO_Init(XF16CAM_LAMP_PORT, XF16CAM_LAMP_PIN, &output);
	HAL_GPIO_WritePin(XF16CAM_LAMP_PORT, XF16CAM_LAMP_PIN, GPIO_PIN_LOW);
	printf("xf16cam board: PA14 bell=%s PA22 reset=%s PB03 LED PA12 lamp\n",
	       xf16cam_board_mode_button_pressed() ? "pressed" : "released",
	       xf16cam_board_reset_button_pressed() ? "pressed" : "released");

	if (OS_ThreadCreate(&g_notify_thread, "xf16cam-ntfy", xf16cam_notify_task,
	                    NULL, OS_THREAD_PRIO_APP, XF16CAM_NOTIFY_STACK_SIZE) != OS_OK) {
		printf("xf16cam notify thread create failed\n");
	}
	if (OS_ThreadCreate(&g_board_thread, "xf16cam-board", xf16cam_board_task,
	                    NULL, OS_THREAD_PRIO_APP, XF16CAM_BOARD_STACK_SIZE) != OS_OK) {
		printf("xf16cam board thread create failed\n");
		return -1;
	}
	return 0;
}

void xf16cam_board_set_ready(void)
{
	g_board_ready = 1;
}

void xf16cam_board_prepare_sleep(void)
{
	g_board_sleeping = 1;
	g_board_ready = 0;
	HAL_GPIO_WritePin(XF16CAM_LED_PORT, XF16CAM_LED_PIN, GPIO_PIN_LOW);
	HAL_GPIO_WritePin(XF16CAM_LAMP_PORT, XF16CAM_LAMP_PIN, GPIO_PIN_LOW);
}

__xip_text
uint32_t xf16cam_board_stack_min_free(void)
{
	return OS_ThreadGetStackMinFreeSize(&g_board_thread);
}
