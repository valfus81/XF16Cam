#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "audio/manager/audio_manager.h"
#include "audio/pcm/audio_pcm.h"
#include "compiler.h"
#include "kernel/os/os.h"
#include "lwip/sockets.h"

#include "xf16cam_audio.h"
#include "xf16cam_config.h"
#include "xf16cam_media.h"

#define XF16CAM_AUDIO_RATE           (8000)
#define XF16CAM_AUDIO_RING_PACKETS   (8)
#define XF16CAM_AUDIO_STACK_SIZE     (1536)
#define XF16CAM_AUDIO_OUT_STACK_SIZE (2048)
#define XF16CAM_AUDIO_HTTP_STACK     (1536)
#define XF16CAM_AUDIO_MIC_LEVEL      (VOLUME_LEVEL3)
#define XF16CAM_AUDIO_SPK_LEVEL      (VOLUME_LEVEL25)
#define XF16CAM_AUDIO_WARMUP_PACKETS (105)
#define XF16CAM_AUDIO_OUT_IDLE_MS    (400U)

typedef struct {
	uint8_t pcmu[XF16CAM_AUDIO_SAMPLES_PER_PACKET];
	uint32_t timestamp;
	volatile uint32_t generation;
} XF16CamAudioPacket;

static OS_Thread_t g_audio_thread;
static OS_Thread_t g_audio_out_thread;
static OS_Thread_t g_audio_http_thread;
static OS_Mutex_t g_audio_lock;
static int g_audio_lock_ready;
static XF16CamAudioPacket g_audio_ring[XF16CAM_AUDIO_RING_PACKETS];
static volatile uint32_t g_audio_packets;
static XF16CamAudioInfo g_audio_info;
static volatile uint32_t g_audio_users;
static volatile int g_audio_http_active;
static volatile int g_audio_update_quiesced = 1;
static volatile int g_audio_out_quiesced = 1;
static volatile int g_audio_out_beep;

static int xf16cam_audio_send_all(int fd, const void *data, uint32_t length)
{
	const uint8_t *cursor = data;

	while (length > 0) {
		int sent = send(fd, cursor, length, 0);
		if (sent <= 0)
			return -1;
		cursor += sent;
		length -= (uint32_t)sent;
	}
	return 0;
}

/* ITU-T G.711 mu-law encoder. */
static uint8_t xf16cam_mulaw(int16_t sample)
{
	static const int16_t ends[8] = { 0xff, 0x1ff, 0x3ff, 0x7ff, 0xfff, 0x1fff, 0x3fff, 0x7fff };
	int value = sample;
	int mask;
	int segment;
	uint8_t encoded;

	if (value < 0) {
		value = -value;
		mask = 0x7f;
	} else {
		mask = 0xff;
	}
	if (value > 32635)
		value = 32635;
	value += 132;
	for (segment = 0; segment < 8 && value > ends[segment]; ++segment)
		;
	encoded = (uint8_t)((segment << 4) | ((value >> (segment + 3)) & 0x0f));
	return encoded ^ mask;
}

/* ITU-T G.711 mu-law decoder. */
static int16_t xf16cam_ulaw_decode(uint8_t u)
{
	int t;

	u = (uint8_t)~u;
	t = ((u & 0x0f) << 3) + 0x84;
	t <<= (u & 0x70) >> 4;
	return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

static void xf16cam_audio_task(void *arg)
{
	struct pcm_config config;
	int16_t pcm[XF16CAM_AUDIO_SAMPLES_PER_PACKET];
	int opened = 0;
	unsigned int warmup_packets = 0;
	(void)arg;

	memset(&config, 0, sizeof(config));
	config.channels = 1;
	config.format = PCM_FORMAT_S16_LE;
	config.period_count = 2;
	config.period_size = XF16CAM_AUDIO_SAMPLES_PER_PACKET;
	config.rate = XF16CAM_AUDIO_RATE;
	g_audio_info.available = 1;
	g_audio_update_quiesced = 1;
	printf("xf16cam audio: AMIC ready; capture starts on demand\n");
	while (1) {
		uint32_t packet = g_audio_packets;
		XF16CamAudioPacket *slot = &g_audio_ring[packet % XF16CAM_AUDIO_RING_PACKETS];
		uint32_t total = 0;
		uint16_t peak = 0;
		int i;

		if (xf16cam_update_active() || g_audio_users == 0) {
			if (opened) {
				snd_pcm_close(AUDIO_SND_CARD_DEFAULT, PCM_IN);
				opened = 0;
				g_audio_info.active = 0;
			}
			g_audio_update_quiesced = 1;
			while (xf16cam_update_active())
				OS_MSleep(20);
			OS_MSleep(20);
			continue;
		}
		if (!opened) {
			g_audio_update_quiesced = 0;
			audio_manager_handler(AUDIO_SND_CARD_DEFAULT, AUDIO_MANAGER_SET_VOLUME_LEVEL,
			                      AUDIO_IN_DEV_AMIC, XF16CAM_AUDIO_MIC_LEVEL);
			if (snd_pcm_open(AUDIO_SND_CARD_DEFAULT, PCM_IN, &config) != 0) {
				printf("xf16cam audio: AMIC open failed\n");
				g_audio_info.available = 0;
				g_audio_update_quiesced = 1;
				OS_ThreadDelete(&g_audio_thread);
				return;
			}
			opened = 1;
			warmup_packets = XF16CAM_AUDIO_WARMUP_PACKETS;
			g_audio_info.active = 1;
			printf("xf16cam audio: AMIC warming for %u ms, gain_level=%u\n",
			       (unsigned int)(XF16CAM_AUDIO_WARMUP_PACKETS * 20U),
			       (unsigned int)XF16CAM_AUDIO_MIC_LEVEL);
		}
		if (xf16cam_update_active()) {
			snd_pcm_close(AUDIO_SND_CARD_DEFAULT, PCM_IN);
			opened = 0;
			g_audio_info.active = 0;
			g_audio_update_quiesced = 1;
			while (xf16cam_update_active())
				OS_MSleep(20);
			continue;
		}
		if (snd_pcm_read(AUDIO_SND_CARD_DEFAULT, pcm, sizeof(pcm)) != sizeof(pcm)) {
			g_audio_info.read_errors++;
			OS_MSleep(20);
			continue;
		}
		if (warmup_packets > 0) {
			memset(slot->pcmu, 0xff, sizeof(slot->pcmu));
			if (--warmup_packets == 0)
				printf("xf16cam audio: AMIC settled, live PCMU/8000 audio\n");
		} else {
			for (i = 0; i < XF16CAM_AUDIO_SAMPLES_PER_PACKET; ++i) {
				uint16_t magnitude = pcm[i] == INT16_MIN ? 32768U :
				                     (uint16_t)(pcm[i] < 0 ? -pcm[i] : pcm[i]);
				if (magnitude > peak)
					peak = magnitude;
				total += magnitude;
				slot->pcmu[i] = xf16cam_mulaw(pcm[i]);
			}
		}
		slot->timestamp = packet * XF16CAM_AUDIO_SAMPLES_PER_PACKET;
		slot->generation = packet + 1;
		g_audio_info.peak = peak;
		g_audio_info.mean = (uint16_t)(total / XF16CAM_AUDIO_SAMPLES_PER_PACKET);
		g_audio_info.packets = packet + 1;
		g_audio_packets = packet + 1;
	}
}

static void xf16cam_audio_out_task(void *arg)
{
	static const int16_t beep_cycle[8] = {
		0, 8485, 12000, 8485, 0, -8485, -12000, -8485
	};
	struct pcm_config config;
	struct sockaddr_in addr;
	uint8_t rx_buf[640];
	int16_t pcm_out[XF16CAM_AUDIO_SAMPLES_PER_PACKET];
	int sock;
	int opened = 0;
	int timeout_ms = 100;
	uint32_t last_rx_ms = 0;
	(void)arg;

	memset(&config, 0, sizeof(config));
	config.channels = 1;
	config.format = PCM_FORMAT_S16_LE;
	config.period_count = 4;
	config.period_size = XF16CAM_AUDIO_SAMPLES_PER_PACKET;
	config.rate = XF16CAM_AUDIO_RATE;

	sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (sock < 0) {
		printf("xf16cam audio out: UDP socket failed\n");
		g_audio_out_quiesced = 1;
		OS_ThreadDelete(&g_audio_out_thread);
		return;
	}
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout_ms, sizeof(timeout_ms));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(XF16CAM_AUDIO_UDP_PORT);
	addr.sin_addr.s_addr = INADDR_ANY;
	if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		printf("xf16cam audio out: UDP bind failed\n");
		closesocket(sock);
		g_audio_out_quiesced = 1;
		OS_ThreadDelete(&g_audio_out_thread);
		return;
	}
	printf("xf16cam audio out: LOUTP ready on UDP port %u (PCMU/8000)\n",
	       (unsigned int)XF16CAM_AUDIO_UDP_PORT);

	while (1) {
		int received;

		if (xf16cam_update_active()) {
			if (opened) {
				snd_pcm_close(AUDIO_SND_CARD_DEFAULT, PCM_OUT);
				opened = 0;
			}
			g_audio_out_quiesced = 1;
			while (xf16cam_update_active())
				OS_MSleep(20);
			continue;
		}

		if (g_audio_out_beep) {
			int p;
			int i;
			g_audio_out_beep = 0;
			if (!opened) {
				g_audio_out_quiesced = 0;
				audio_manager_handler(AUDIO_SND_CARD_DEFAULT,
				                      AUDIO_MANAGER_SET_VOLUME_LEVEL,
				                      AUDIO_OUT_DEV_SPK, XF16CAM_AUDIO_SPK_LEVEL);
				if (snd_pcm_open(AUDIO_SND_CARD_DEFAULT, PCM_OUT, &config) == 0) {
					opened = 1;
				} else {
					printf("xf16cam audio out: DAC open failed\n");
					g_audio_out_quiesced = 1;
				}
			}
			if (opened) {
				for (i = 0; i < XF16CAM_AUDIO_SAMPLES_PER_PACKET; ++i)
					pcm_out[i] = beep_cycle[i & 7];
				for (p = 0; p < 25 && !xf16cam_update_active(); ++p)
					snd_pcm_write(AUDIO_SND_CARD_DEFAULT, pcm_out, sizeof(pcm_out));
				last_rx_ms = OS_TicksToMSecs(OS_GetTicks());
			}
		}

		received = recvfrom(sock, rx_buf, sizeof(rx_buf), 0, NULL, NULL);
		if (received > 0) {
			int offset = 0;
			if (!opened) {
				g_audio_out_quiesced = 0;
				audio_manager_handler(AUDIO_SND_CARD_DEFAULT,
				                      AUDIO_MANAGER_SET_VOLUME_LEVEL,
				                      AUDIO_OUT_DEV_SPK, XF16CAM_AUDIO_SPK_LEVEL);
				if (snd_pcm_open(AUDIO_SND_CARD_DEFAULT, PCM_OUT, &config) == 0) {
					opened = 1;
				} else {
					printf("xf16cam audio out: DAC open failed\n");
					g_audio_out_quiesced = 1;
					continue;
				}
			}
			while (offset < received && !xf16cam_update_active()) {
				int chunk = received - offset;
				int i;
				if (chunk > XF16CAM_AUDIO_SAMPLES_PER_PACKET)
					chunk = XF16CAM_AUDIO_SAMPLES_PER_PACKET;
				for (i = 0; i < chunk; ++i)
					pcm_out[i] = xf16cam_ulaw_decode(rx_buf[offset + i]);
				snd_pcm_write(AUDIO_SND_CARD_DEFAULT, pcm_out,
				              (uint32_t)(chunk * (int)sizeof(int16_t)));
				offset += chunk;
			}
			last_rx_ms = OS_TicksToMSecs(OS_GetTicks());
		} else if (opened &&
		           OS_TicksToMSecs(OS_GetTicks()) - last_rx_ms >= XF16CAM_AUDIO_OUT_IDLE_MS) {
			snd_pcm_close(AUDIO_SND_CARD_DEFAULT, PCM_OUT);
			opened = 0;
			g_audio_out_quiesced = 1;
		}
	}
}

void xf16cam_audio_beep(void)
{
	g_audio_out_beep = 1;
}

int xf16cam_audio_start(void)
{
	memset(&g_audio_info, 0, sizeof(g_audio_info));
	memset(g_audio_ring, 0, sizeof(g_audio_ring));
	g_audio_packets = 0;
	g_audio_users = 0;
	g_audio_update_quiesced = 1;
	g_audio_out_quiesced = 1;
	g_audio_out_beep = 0;
	if (OS_MutexCreate(&g_audio_lock) != OS_OK)
		return -1;
	g_audio_lock_ready = 1;
	if (OS_ThreadCreate(&g_audio_thread, "xf16cam-audio", xf16cam_audio_task, NULL,
	                    OS_THREAD_PRIO_APP, XF16CAM_AUDIO_STACK_SIZE) != OS_OK) {
		OS_MutexDelete(&g_audio_lock);
		g_audio_lock_ready = 0;
		return -1;
	}
	if (OS_ThreadCreate(&g_audio_out_thread, "xf16cam-audio-out", xf16cam_audio_out_task,
	                    NULL, OS_THREAD_PRIO_APP, XF16CAM_AUDIO_OUT_STACK_SIZE) != OS_OK) {
		printf("xf16cam audio out: thread create failed\n");
	}
	return 0;
}

__xip_text
int xf16cam_audio_acquire(void)
{
	int result = -1;

	if (!g_audio_lock_ready || OS_MutexLock(&g_audio_lock, OS_WAIT_FOREVER) != OS_OK)
		return -1;
	if (!xf16cam_update_active() && g_audio_info.available && g_audio_users < UINT32_MAX) {
		++g_audio_users;
		result = 0;
	}
	OS_MutexUnlock(&g_audio_lock);
	return result;
}

__xip_text
void xf16cam_audio_release(void)
{
	if (!g_audio_lock_ready || OS_MutexLock(&g_audio_lock, OS_WAIT_FOREVER) != OS_OK)
		return;
	if (g_audio_users > 0)
		--g_audio_users;
	OS_MutexUnlock(&g_audio_lock);
}

static void xf16cam_audio_http_task(void *arg)
{
	static const char header[] =
		"HTTP/1.1 200 OK\r\nContent-Type: audio/basic\r\n"
		"Cache-Control: no-store\r\nConnection: close\r\n\r\n";
	uint8_t pcmu[XF16CAM_AUDIO_SAMPLES_PER_PACKET];
	uint32_t cursor = xf16cam_audio_cursor();
	uint32_t timestamp;
	int fd = (int)(intptr_t)arg;

	if (xf16cam_audio_send_all(fd, header, sizeof(header) - 1) == 0) {
		printf("xf16cam WEB audio: PCMU/8000 client connected\n");
		while (!xf16cam_update_active() && xf16cam_media_client_connected(fd)) {
			int ready = xf16cam_audio_read(&cursor, pcmu, &timestamp);
			(void)timestamp;
			if (ready > 0) {
				if (xf16cam_audio_send_all(fd, pcmu, sizeof(pcmu)) != 0)
					break;
			} else {
				OS_MSleep(5);
			}
		}
	}
	closesocket(fd);
	xf16cam_audio_release();
	printf("xf16cam WEB audio client stopped\n");
	OS_ThreadSetInvalid(&g_audio_http_thread);
	__sync_synchronize();
	g_audio_http_active = 0;
	OS_ThreadDelete(NULL);
}

int xf16cam_audio_http_start(int fd)
{
	int timeout = 2000;

	if (xf16cam_update_active() || !g_audio_info.available || g_audio_http_active ||
	    xf16cam_audio_acquire() != 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	g_audio_http_active = 1;
	if (OS_ThreadCreate(&g_audio_http_thread, "xf16cam-web-audio", xf16cam_audio_http_task,
	                    (void *)(intptr_t)fd, OS_THREAD_PRIO_APP,
	                    XF16CAM_AUDIO_HTTP_STACK) != OS_OK) {
		g_audio_http_active = 0;
		xf16cam_audio_release();
		return -1;
	}
	return 0;
}

int xf16cam_audio_update_ready(void)
{
	return g_audio_update_quiesced && g_audio_out_quiesced && !g_audio_http_active;
}

const XF16CamAudioInfo *xf16cam_audio_info(void)
{
	return &g_audio_info;
}

uint32_t xf16cam_audio_cursor(void)
{
	return g_audio_packets;
}

int xf16cam_audio_read(uint32_t *cursor, uint8_t *pcmu, uint32_t *timestamp)
{
	uint32_t available = g_audio_packets;
	XF16CamAudioPacket *slot;
	uint32_t generation;

	if (*cursor == available)
		return 0;
	if (available - *cursor > XF16CAM_AUDIO_RING_PACKETS)
		*cursor = available - XF16CAM_AUDIO_RING_PACKETS;
	slot = &g_audio_ring[*cursor % XF16CAM_AUDIO_RING_PACKETS];
	generation = *cursor + 1;
	if (slot->generation != generation)
		return 0;
	memcpy(pcmu, slot->pcmu, XF16CAM_AUDIO_SAMPLES_PER_PACKET);
	*timestamp = slot->timestamp;
	if (slot->generation != generation)
		return 0;
	(*cursor)++;
	return 1;
}

uint32_t xf16cam_audio_stack_min_free(void)
{
	return OS_ThreadGetStackMinFreeSize(&g_audio_thread);
}
