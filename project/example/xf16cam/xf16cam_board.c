#include <stdio.h>

#include "kernel/os/os.h"
#include "driver/chip/hal_gpio.h"
#include "driver/chip/hal_prcm.h"
#include "driver/chip/hal_wdg.h"

#include "xf16cam_board.h"
#include "xf16cam_config.h"
#include "xf16cam_storage.h"

#define XF16CAM_LED_PORT             GPIO_PORT_B
#define XF16CAM_LED_PIN              GPIO_PIN_3
#define XF16CAM_BUTTON_POLL_MS       (50)
#define XF16CAM_BOARD_STACK_SIZE     (1024)

static OS_Thread_t g_board_thread;
static volatile int g_board_ready;
static volatile int g_board_sleeping;

int xf16cam_board_mode_button_pressed(void)
{
	return 0;
}

int xf16cam_board_reset_button_pressed(void)
{
	return 0;
}

static void xf16cam_board_task(void *arg)
{
	unsigned int blink_ms = 0;
	int led = 0;

	(void)arg;
	while (1) {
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

		OS_MSleep(XF16CAM_BUTTON_POLL_MS);
	}
}

int xf16cam_board_init(void)
{
	GPIO_InitParam output = {
		.mode = GPIOx_Pn_F1_OUTPUT,
		.driving = GPIO_DRIVING_LEVEL_1,
		.pull = GPIO_PULL_NONE,
	};

	HAL_GPIO_Init(XF16CAM_LED_PORT, XF16CAM_LED_PIN, &output);
	HAL_GPIO_WritePin(XF16CAM_LED_PORT, XF16CAM_LED_PIN, GPIO_PIN_LOW);
	printf("xf16cam board: PB03 status LED\n");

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
}

__xip_text
uint32_t xf16cam_board_stack_min_free(void)
{
	return OS_ThreadGetStackMinFreeSize(&g_board_thread);
}
