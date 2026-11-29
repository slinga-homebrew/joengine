/*
** Jo Sega Saturn Engine
** Copyright (c) 2012-2020, Johannes Fetz (johannesfetz@gmail.com)
** All rights reserved.
**
** Redistribution and use in source and binary forms, with or without
** modification, are permitted provided that the following conditions are met:
**     * Redistributions of source code must retain the above copyright
**       notice, this list of conditions and the following disclaimer.
**     * Redistributions in binary form must reproduce the above copyright
**       notice, this list of conditions and the following disclaimer in the
**       documentation and/or other materials provided with the distribution.
**     * Neither the name of the Johannes Fetz nor the
**       names of its contributors may be used to endorse or promote products
**       derived from this software without specific prior written permission.
**
** THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AN
** ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
** WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
** DISCLAIMED. IN NO EVENT SHALL Johannes Fetz BE LIABLE FOR ANY
** DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
** (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
** LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
** ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
** (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
** SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

/*
 * NetLink firmware dump: reads the modem's 128 KB controller ROM over the
 * serial link and checks it against the CRC32s of a known-good dump.
 *
 * The firmware has an undocumented S-record loader, AT** ("Download
 * initiated .."; command mode and 8N1 only). It copies S3 records into the
 * controller's RAM, answers '.' per record, and on S7 jumps to the first
 * record's address. payload/payload.s is a 115-byte program for it that maps
 * each of the 16 ROM pages into $6000-$7FFF with interrupts off and sends
 *     "NLDUMP1\n", 131072 ROM bytes, 16-bit byte sum (lo, hi)
 * through the host FIFO, then restarts the firmware through its reset vector.
 * The modem does not drop bytes: it waits while the FIFO is full.
 *
 * The received image stays in g_dump (e.g. to read it out of an emulator or
 * debugger). Rebuild netlink_dump_payload.h with payload/gen_payload.py.
 */
#include <jo/jo.h>
#include <jo/modem.h>
#include <string.h>
#include "netlink_dump_payload.h"

#define DUMP_HEADER        "NLDUMP1\n"
#define RX_IDLE_FRAMES     (5 * 60)     /* no byte for 5 s: give up */
#define HEADER_FRAMES      (3 * 60)     /* payload start -> header */
#define LOADER_ACK_TIMEOUT MODEM_TIMEOUT

typedef enum {
    STAGE_INIT = 0,
    STAGE_PROBING,      /* modem_probe() (blocking, short) */
    STAGE_MENU,         /* pick the serial rate */
    STAGE_LOADING,      /* AT**, S-records (blocking, well under a second) */
    STAGE_RECEIVING,    /* header + image + sum, read every frame */
    STAGE_CHECK_MODEM,  /* does the restarted firmware answer AT? */
    STAGE_DONE,
    STAGE_FAILED,
} stage_t;

typedef struct {
    const char *name;
    uint16_t divisor;
    unsigned int baud;
} rate_t;

static const rate_t g_rates[] = {
    { "A", MODEM_BAUD_14400,  14400  },
    { "B", MODEM_BAUD_57600,  57600  },
    { "C", MODEM_BAUD_115200, 115200 },
};

static saturn_uart16550_t g_uart;
static bool g_modem_present = false;
static stage_t g_stage = STAGE_INIT;
static const char *g_msg = "";
static const rate_t *g_rate = &g_rates[0];

unsigned char g_dump[ROM_SIZE + 2];     /* the image, then the payload's sum (lo, hi) */
static unsigned int g_received = 0;     /* bytes of g_dump filled */
static unsigned int g_header_pos = 0;   /* bytes of DUMP_HEADER matched */
static unsigned int g_stage_start = 0;  /* VBLANK count */
static unsigned int g_last_rx = 0;      /* VBLANK count of the last byte */
static unsigned int g_elapsed_frames = 0;

static unsigned int g_crc_table[256];
static unsigned int g_page_crc[ROM_PAGES];
static unsigned int g_rom_crc = 0;
static unsigned int g_sum = 0;          /* computed here */
static unsigned int g_sent_sum = 0;     /* from the payload */
static int g_bad_pages = 0;
static bool g_modem_back = false;

static void set_stage(stage_t stage, const char *msg)
{
    g_stage = stage;
    g_msg = msg;
    g_stage_start = jo_core_get_vblank_count();
}

static unsigned int stage_frames(void)
{
    return jo_core_get_vblank_count() - g_stage_start;
}

static void wait_frames(unsigned int frames)
{
    unsigned int start = jo_core_get_vblank_count();

    while (jo_core_get_vblank_count() - start < frames)
        ;
}

/*============================================================================
 * CRC32 (IEEE, as zlib.crc32 in gen_payload.py)
 *============================================================================*/

static void crc32_init(void)
{
    for (unsigned int i = 0; i < 256; i++) {
        unsigned int c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        g_crc_table[i] = c;
    }
}

static unsigned int crc32_update(unsigned int crc, const unsigned char *p, unsigned int len)
{
    crc = ~crc;
    while (len--)
        crc = g_crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/*============================================================================
 * Loading the payload
 *============================================================================*/

/* Read one line (CR/LF stripped, empty lines skipped) into buf; false on timeout */
static bool read_line(char *buf, int size, uint32_t timeout)
{
    int len = 0;

    for (;;) {
        int c = saturn_uart_getc_timeout(&g_uart, timeout);
        if (c < 0)
            return false;
        if (c == '\r' || c == '\n') {
            if (len == 0)
                continue;
            buf[len] = '\0';
            return true;
        }
        if (len < size - 1)
            buf[len++] = (char)c;
    }
}

/* Wait for the loader's '.' after an S3 record */
static bool wait_record_ack(void)
{
    for (;;) {
        int c = saturn_uart_getc_timeout(&g_uart, LOADER_ACK_TIMEOUT);
        if (c < 0)
            return false;
        if (c == '.')
            return true;
    }
}

static const char *load_payload(void)
{
    char line[MODEM_LINE_MAX];

    /* new rate first: the firmware follows the divisor the Saturn writes */
    saturn_uart_set_divisor(&g_uart, g_rate->divisor);
    wait_frames(6);
    saturn_uart_flush_rx(&g_uart);
    if (modem_send_command(&g_uart, "ATE0", MODEM_TIMEOUT) != MODEM_OK)
        return "No OK at the new rate";

    saturn_uart_flush_rx(&g_uart);
    saturn_uart_puts(&g_uart, "AT**\r");
    for (;;) {
        if (!read_line(line, sizeof(line), MODEM_TIMEOUT))
            return "No reply to AT**";
        if (strncmp(line, "Download", 8) == 0)
            break;
        if (strncmp(line, "ERROR", 5) == 0)
            return "AT** refused (online? not 8N1?)";
    }
    /* the loader starts 200 ms after the message */
    wait_frames(30);
    saturn_uart_flush_rx(&g_uart);

    for (unsigned int i = 0; i < PAYLOAD_SREC_COUNT; i++) {
        const char *rec = g_payload_srec[i];

        saturn_uart_puts(&g_uart, rec);
        if (rec[1] == '7')
            break;              /* S7: the loader jumps to the payload, no '.' */
        saturn_uart_puts(&g_uart, "\r\n");
        if (!wait_record_ack())
            return "Loader did not ack a record";
    }
    return NULL;
}

/*============================================================================
 * Receiving and checking the image
 *============================================================================*/

static void check_image(void)
{
    g_sum = 0;
    for (unsigned int i = 0; i < ROM_SIZE; i++)
        g_sum += g_dump[i];
    g_sum &= 0xFFFF;
    g_sent_sum = g_dump[ROM_SIZE] | (g_dump[ROM_SIZE + 1] << 8);

    g_bad_pages = 0;
    for (unsigned int p = 0; p < ROM_PAGES; p++) {
        g_page_crc[p] = crc32_update(0, g_dump + p * ROM_PAGE_SIZE, ROM_PAGE_SIZE);
        if (g_page_crc[p] != g_expected_page_crc32[p])
            g_bad_pages++;
    }
    g_rom_crc = crc32_update(0, g_dump, ROM_SIZE);
}

/* Read until the next VBLANK, so the progress line keeps updating */
static void receive_some(void)
{
    unsigned int frame = jo_core_get_vblank_count();

    while (jo_core_get_vblank_count() == frame && g_received < sizeof(g_dump)) {
        if (!saturn_uart_rx_ready(&g_uart))
            continue;
        unsigned char c = saturn_uart_reg_read(&g_uart, SATURN_UART_RBR);

        g_last_rx = jo_core_get_vblank_count();
        if (g_header_pos < sizeof(DUMP_HEADER) - 1) {
            /* skip anything before the header */
            if (c == (unsigned char)DUMP_HEADER[g_header_pos])
                g_header_pos++;
            else
                g_header_pos = (c == (unsigned char)DUMP_HEADER[0]) ? 1 : 0;
            continue;
        }
        g_dump[g_received++] = c;
    }
}

/*============================================================================
 * Callbacks
 *============================================================================*/

static void dump_update(void)
{
    const char *err;

    switch (g_stage) {
    case STAGE_INIT:
        if (!g_modem_present) {
            set_stage(STAGE_FAILED, "No NetLink found");
            return;
        }
        set_stage(STAGE_PROBING, "Probing modem...");
        break;

    case STAGE_PROBING:
        if (stage_frames() < 2)
            return;             /* let the message show before blocking */
        if (modem_probe(&g_uart) != MODEM_OK) {
            set_stage(STAGE_FAILED, "No modem response");
            return;
        }
        set_stage(STAGE_MENU, "Pick a serial rate");
        break;

    case STAGE_MENU:
        for (unsigned int i = 0; i < sizeof(g_rates) / sizeof(g_rates[0]); i++) {
            static const jo_gamepad_keys keys[] = { JO_KEY_A, JO_KEY_B, JO_KEY_C };
            if (jo_is_input_key_down(0, keys[i])) {
                g_rate = &g_rates[i];
                set_stage(STAGE_LOADING, "Uploading payload (AT**)...");
            }
        }
        break;

    case STAGE_LOADING:
        if (stage_frames() < 2)
            return;
        err = load_payload();
        if (err != NULL) {
            set_stage(STAGE_FAILED, err);
            return;
        }
        g_received = 0;
        g_header_pos = 0;
        g_last_rx = jo_core_get_vblank_count();
        set_stage(STAGE_RECEIVING, "Receiving ROM...");
        break;

    case STAGE_RECEIVING:
        receive_some();
        if (g_received == sizeof(g_dump)) {
            g_elapsed_frames = stage_frames();
            check_image();
            set_stage(STAGE_CHECK_MODEM, "Waiting for the modem to restart...");
            return;
        }
        if (g_header_pos < sizeof(DUMP_HEADER) - 1) {
            if (stage_frames() > HEADER_FRAMES)
                set_stage(STAGE_FAILED, "Payload did not start");
        } else if (jo_core_get_vblank_count() - g_last_rx > RX_IDLE_FRAMES) {
            set_stage(STAGE_FAILED, "Transfer stalled");
        }
        break;

    case STAGE_CHECK_MODEM:
        if (stage_frames() < 2 * 60)
            return;
        g_modem_back = (modem_probe(&g_uart) == MODEM_OK);
        set_stage(STAGE_DONE, g_bad_pages == 0 && g_sum == g_sent_sum
                  ? "Firmware matches" : "Firmware DIFFERS");
        break;

    case STAGE_DONE:
    case STAGE_FAILED:
        break;
    }
}

static void dump_draw(void)
{
    jo_printf(9, 1, "NetLink Firmware Dump");
    jo_printf(1, 3, "%-38.38s", g_msg);

    switch (g_stage) {
    case STAGE_MENU:
        for (unsigned int i = 0; i < sizeof(g_rates) / sizeof(g_rates[0]); i++)
            jo_printf(1, 5 + i, "%s: dump at %6u bps", g_rates[i].name, g_rates[i].baud);
        jo_printf(1, 9, "128 KB: ~%u s at 14400, ~%u s at 115200",
                  ROM_SIZE / 1440 + 1, ROM_SIZE / 11520 + 1);
        break;

    case STAGE_RECEIVING:
        jo_printf(1, 5, "%-38s", "");
        jo_printf(1, 6, "%-38s", "");
        jo_printf(1, 7, "%-38s", "");
        jo_printf(1, 8, "%-38s", "");
        jo_printf(1, 9, "%-38s", "");
        jo_printf(1, 5, "%6u / %u bytes at %u bps", g_received, ROM_SIZE, g_rate->baud);
        jo_printf(1, 6, "%3u s", stage_frames() / jo_core_get_refresh_rate());
        break;

    case STAGE_CHECK_MODEM:
    case STAGE_DONE:
        jo_printf(1, 5, "Page File    CRC32    expected");
        for (unsigned int p = 0; p < ROM_PAGES; p++)
            jo_printf(1, 6 + p, " %2u  %05X %08X %08X %s", p, p * ROM_PAGE_SIZE,
                      g_page_crc[p], g_expected_page_crc32[p],
                      g_page_crc[p] == g_expected_page_crc32[p] ? "ok " : "BAD");
        jo_printf(1, 23, "Image CRC32 %08X (expect %08X)", g_rom_crc, EXPECTED_ROM_CRC32);
        jo_printf(1, 24, "Byte sum %04X, payload sent %04X %s", g_sum, g_sent_sum,
                  g_sum == g_sent_sum ? "  " : "!!");
        jo_printf(1, 25, "%u s at %u bps", g_elapsed_frames / jo_core_get_refresh_rate(),
                  g_rate->baud);
        if (g_stage == STAGE_DONE)
            jo_printf(1, 26, "Modem restarted: %-3s", g_modem_back ? "yes" : "NO");
        break;

    default:
        break;
    }
}

void jo_main(void)
{
    jo_core_init(JO_COLOR_Black);
    crc32_init();

    g_modem_present = modem_is_present();
    if (g_modem_present)
        modem_get_uart(&g_uart);

    jo_core_add_callback(dump_draw);
    jo_core_add_callback(dump_update);
    jo_core_run();
}
