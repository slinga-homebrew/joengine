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
#include <jo/jo.h>
#include <jo/modem.h>

/*============================================================================
 * Configuration
 *============================================================================*/

#define CONNECT_DIAL_NUMBER   "199407"

/* Sent one by one with modem_async_command() after the probe */
static const char * const g_init_commands[] = {
    "ATZ",      /* stored profile (NVRAM) */
    "ATE0",     /* no echo */
    "ATX3",     /* extended result codes, no dial tone wait */
    "ATV1",     /* text result codes */
    "AT&K3",    /* RTS/CTS flow control */
    "ATW2",     /* CONNECT reports the line rate (W0, the default, reports the serial rate) */
};
#define INIT_COMMAND_COUNT  (sizeof(g_init_commands) / sizeof(g_init_commands[0]))

/*============================================================================
 * Connection State Machine
 *
 * Only the probe blocks (about a second, once). Initialisation, dialing and
 * hanging up run in the background with modem_async_*(): each frame
 * modem_async_poll() advances them, so the screen keeps updating and the
 * dial can be cancelled.
 *============================================================================*/

typedef enum {
    CONNECT_STAGE_INIT = 0,
    CONNECT_STAGE_SHOW_PROBE,    /* Display "Probing modem..." */
    CONNECT_STAGE_PROBING,       /* modem_probe() (blocking, short) */
    CONNECT_STAGE_MODEM_INIT,    /* AT init commands, non-blocking */
    CONNECT_STAGE_IDLE,          /* Ready: A dials */
    CONNECT_STAGE_DIALING,       /* modem_async_dial(), B cancels */
    CONNECT_STAGE_CONNECTED,     /* Data; hold START to hang up; carrier loss -> idle */
    CONNECT_STAGE_HANGING_UP,    /* modem_async_hangup() */
    CONNECT_STAGE_FAILED,        /* No modem / init failed */
} connect_stage_t;

// heartbeat message to send periodically (shown newest first, so stored reversed)
const char g_heartbeat[] = "LOOC si sihT ";
unsigned int g_heartbeat_counter = 0;

unsigned char g_recv_buf[16] = {0};
unsigned char g_send_buf[16] = {0};

unsigned int g_frame = 0;
unsigned int g_netlink_sprite_id = 0;
unsigned int g_x_sprite_id = 0;

bool g_modem_detected = false;
connect_stage_t g_connect_stage = CONNECT_STAGE_INIT;
saturn_uart16550_t g_uart = {0};
char* g_connect_msg = JO_NULL;
char g_connect_msg_buf[MODEM_LINE_MAX];
int g_service_status = 0;          /* last modem_service() result */
unsigned int g_init_step = 0;      /* next entry of g_init_commands */
unsigned int g_stage_start = 0;    /* VBLANK count when the stage started */
bool g_cancel_sent = false;        /* dial cancel requested */
bool g_carrier_seen = false;       /* DCD seen high since CONNECT */
unsigned int g_start_held = 0;     /* frames START has been held (hang-up) */

// callbacks
void my_connecting_update(void);
void my_modem_service(void);
void my_modem_recv(void);
void my_modem_send(void);
void my_gamepad(void);
void my_draw(void);
void my_frame_counter(void);

// helpers
void prepend_array(unsigned char* array, unsigned int array_size, unsigned char val);
char convert_button_to_char(void);

void jo_main(void)
{
    jo_core_init(JO_COLOR_Black);

    // detect modem/get uart
    g_modem_detected = modem_is_present();
    if (g_modem_detected)
    {
        modem_get_uart(&g_uart);
    }

    // register callbacks
    jo_core_add_callback(my_draw);
    jo_core_add_callback(my_frame_counter);
    jo_core_add_callback(my_gamepad);
    jo_core_add_callback(my_connecting_update);
    jo_core_add_callback(my_modem_service);   /* moves bytes UART <-> rings */
    jo_core_add_callback(my_modem_recv);
    jo_core_add_callback(my_modem_send);

    // load sprites
    g_netlink_sprite_id = jo_sprite_add_tga(JO_ROOT_DIR, "MODEM.TGA", JO_COLOR_Green);
    g_x_sprite_id = jo_sprite_add_tga(JO_ROOT_DIR, "X.TGA", JO_COLOR_Black);

    g_connect_stage = CONNECT_STAGE_INIT;

    jo_core_run();
}

static void set_stage(connect_stage_t stage, char* msg)
{
    g_connect_stage = stage;
    g_connect_msg = msg;
    g_stage_start = jo_core_get_vblank_count();
}

static unsigned int stage_seconds(void)
{
    return (jo_core_get_vblank_count() - g_stage_start) / jo_core_get_refresh_rate();
}

// copy src into dst (size bytes), always terminated
static void copy_string(char* dst, const char* src, unsigned int size)
{
    unsigned int i;

    for (i = 0; i + 1 < size && src[i]; i++)
    {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

// message for a final result: the modem's own line when there is one
static char* result_message(modem_result_t result)
{
    switch (result)
    {
        case MODEM_TIMEOUT_ERR:
            return "TIMEOUT";
        case MODEM_UNKNOWN:
        case MODEM_IN_PROGRESS:
            return "Unknown error";
        default:
            copy_string(g_connect_msg_buf, modem_get_last_response(), sizeof(g_connect_msg_buf));
            return g_connect_msg_buf;
    }
}

// drawing callback
void my_draw(void)
{
    unsigned int i = 0;

    jo_printf(11, 2, "Dial-Up Modem Demo");

    jo_sprite_change_sprite_scale(1.5);
    jo_sprite_draw3D(g_netlink_sprite_id, 0,-40, 500);

    // draw an X if the modem is not present
    if (g_modem_detected == false)
    {
        jo_sprite_draw3D(g_x_sprite_id, 0,-40, 500);
    }
    jo_sprite_restore_sprite_scale();

    jo_printf(1, 18, "Status: (%d) %-25.25s", g_connect_stage, g_connect_msg);

    switch (g_connect_stage)
    {
        case CONNECT_STAGE_IDLE:
            jo_printf(1, 19, "A: dial %-28s", CONNECT_DIAL_NUMBER);
            break;
        case CONNECT_STAGE_DIALING:
            jo_printf(1, 19, "B: cancel   %3ds%-20s", stage_seconds(), "");
            break;
        case CONNECT_STAGE_CONNECTED:
            jo_printf(1, 19, "Hold START: hang up  %6u bps%-6s", modem_get_connect_rate(), "");
            break;
        default:
            jo_printf(1, 19, "%-36s", "");
            break;
    }

    if (g_connect_stage != CONNECT_STAGE_CONNECTED)
    {
        return;
    }

    jo_printf(1, 20, "Send:");
    for (i = 0; i < sizeof(g_send_buf); i++)
    {
        jo_printf(7 + (i * 2), 20, "%c", g_send_buf[i]);
    }

    jo_printf(1, 22, "Recv:");
    for (i = 0; i < sizeof(g_recv_buf); i++)
    {
        jo_printf(7 + (i * 2), 22, "%c", g_recv_buf[i]);
    }

    jo_printf(1, 24, "Press buttons to send data");
    jo_printf(1, 25, "Sends \"This is COOL\" char periodically");
    jo_printf(1, 26, "DCD:%s CTS:%s TX queued:%4d",
              (g_service_status & MODEM_SERVICE_NO_CARRIER) ? "off" : "on ",
              (g_service_status & MODEM_SERVICE_CTS_LOW) ? "low" : "ok ",
              modem_async_tx_pending());
}

// clear the data area of the screen when leaving the connected stage
static void clear_data_lines(void)
{
    int row;

    for (row = 20; row <= 26; row++)
    {
        jo_printf(1, row, "%-38s", "");
    }
}

void my_connecting_update(void)
{
    modem_result_t result;

    switch (g_connect_stage)
    {
        case CONNECT_STAGE_INIT:
            if (!g_modem_detected)
            {
                set_stage(CONNECT_STAGE_FAILED, "No modem");
                return;
            }

            /* Advance to show probe message next frame */
            set_stage(CONNECT_STAGE_SHOW_PROBE, "Probing modem...");
            break;

        case CONNECT_STAGE_SHOW_PROBE:
            /* Let the message render for one frame */
            g_connect_stage = CONNECT_STAGE_PROBING;
            break;

        case CONNECT_STAGE_PROBING:
            /* blocks about a second; the text of SHOW_PROBE is already queued for display */
            if (modem_probe(&g_uart) != MODEM_OK)
            {
                set_stage(CONNECT_STAGE_FAILED, "No modem response");
                return;
            }

            modem_async_reset();
            g_init_step = 0;

            set_stage(CONNECT_STAGE_MODEM_INIT, "Initializing modem...");
            break;

        case CONNECT_STAGE_MODEM_INIT:
            /* one AT command at a time, in the background */
            if (!modem_async_busy())
            {
                if (g_init_step >= INIT_COMMAND_COUNT)
                {
                    set_stage(CONNECT_STAGE_IDLE, "Modem ready");
                    return;
                }
                if (!modem_async_command(&g_uart, g_init_commands[g_init_step], MODEM_ASYNC_COMMAND_FRAMES))
                {
                    set_stage(CONNECT_STAGE_FAILED, "Modem init failed");
                }
                return;
            }

            result = modem_async_poll(&g_uart);
            if (result == MODEM_IN_PROGRESS)
            {
                return;
            }

            if (result != MODEM_OK)
            {
                set_stage(CONNECT_STAGE_FAILED, "Modem init failed");
                return;
            }

            g_init_step++;
            break;

        case CONNECT_STAGE_IDLE:
            if (jo_is_input_key_down(0, JO_KEY_A))
            {
                g_cancel_sent = false;
                if (modem_async_dial(&g_uart, CONNECT_DIAL_NUMBER, MODEM_ASYNC_DIAL_FRAMES))
                {
                    set_stage(CONNECT_STAGE_DIALING, "Dialing " CONNECT_DIAL_NUMBER "...");
                }
            }
            break;

        case CONNECT_STAGE_DIALING:
            if (!g_cancel_sent && jo_is_input_key_down(0, JO_KEY_B))
            {
                /* any character aborts the dial; the result still comes back */
                if (modem_async_cancel(&g_uart))
                {
                    g_cancel_sent = true;
                    g_connect_msg = "Cancelling...";
                }
            }

            result = modem_async_poll(&g_uart);
            if (result == MODEM_IN_PROGRESS)
            {
                return;
            }

            if (result == MODEM_CONNECT)
            {
                /* the modem's line, e.g. "CONNECT 28800" */
                set_stage(CONNECT_STAGE_CONNECTED, result_message(result));
                jo_memset(g_send_buf, 0, sizeof(g_send_buf));
                jo_memset(g_recv_buf, 0, sizeof(g_recv_buf));
                g_carrier_seen = false;
                g_start_held = 0;
                /* no DCD reading yet: modem_service() sets the real state */
                g_service_status = MODEM_SERVICE_NO_CARRIER;
                return;
            }

            set_stage(CONNECT_STAGE_IDLE, g_cancel_sent ? "Dial cancelled" : result_message(result));
            break;

        case CONNECT_STAGE_CONNECTED:
            /* the modem drives DCD from the carrier (AT&C1): only trust it once seen */
            if (!(g_service_status & MODEM_SERVICE_NO_CARRIER))
            {
                g_carrier_seen = true;
            }
            else if (g_carrier_seen)
            {
                /* the modem is back in command mode by itself */
                clear_data_lines();
                set_stage(CONNECT_STAGE_IDLE, "Carrier lost");
                return;
            }

            /* every button sends data, so hanging up is START held for a second
            * (a tap still sends 'S') */
            if (!jo_is_input_key_pressed(0, JO_KEY_START))
            {
                g_start_held = 0;
            }
            else if (++g_start_held >= (unsigned int)jo_core_get_refresh_rate())
            {
                g_start_held = 0;
                if (modem_async_hangup(&g_uart))
                {
                    clear_data_lines();
                    set_stage(CONNECT_STAGE_HANGING_UP, "Hanging up...");
                }
            }

            break;

        case CONNECT_STAGE_HANGING_UP:
            /* DTR drop (AT&D2), then ATH0; +++ fallback if DTR is ignored */
            result = modem_async_poll(&g_uart);
            if (result == MODEM_IN_PROGRESS)
            {
                return;
            }

            set_stage(CONNECT_STAGE_IDLE, (result == MODEM_OK) ? "Hung up" : result_message(result));
            break;

        case CONNECT_STAGE_FAILED:
            break;
    }
}


// callback to check controller 1 input
// if controller input, send via modem
void my_gamepad(void)
{
    unsigned char data = 0;
    int result = 0;

    if (g_connect_stage != CONNECT_STAGE_CONNECTED)
    {
        return;
    }

    if (!jo_is_input_available(0))
    {
        return;
    }

    data = convert_button_to_char();
    if (!data)
    {
        return;
    }

    // queue a single byte; my_modem_service() sends it (never blocks)
    result = modem_async_write(&data, sizeof(data));
    if (result != (int)sizeof(data))
    {
        return;
    }

    prepend_array(g_send_buf, sizeof(g_send_buf), data);
}

// send a heartbeat character over the modem link every 255 frames
// message = "This is COOL"
void my_modem_send(void)
{
    unsigned char data = 0;
    int result = 0;

    if (g_connect_stage != CONNECT_STAGE_CONNECTED)
    {
        return;
    }

    if ((g_frame & 255) != 0)
    {
        return;
    }

    data = g_heartbeat[g_heartbeat_counter];
    g_heartbeat_counter++;

    if (g_heartbeat_counter >= sizeof(g_heartbeat))
    {
        g_heartbeat_counter = 0;
    }

    // queue a single byte; my_modem_service() sends it (never blocks)
    result = modem_async_write(&data, sizeof(data));
    if (result != (int)sizeof(data))
    {
        return;
    }

    prepend_array(g_send_buf, sizeof(g_send_buf), data);
}

// callback to move data between the UART and the async ring buffers
// (drains the whole RX FIFO, sends up to 16 queued bytes when CTS allows).
// While dialing or hanging up, modem_async_poll() does this itself.
void my_modem_service(void)
{
    if (g_connect_stage != CONNECT_STAGE_CONNECTED)
    {
        return;
    }

    g_service_status = modem_service(&g_uart);
}

// callback to consume everything received since the last frame
void my_modem_recv(void)
{
    unsigned char data[32];
    int count = 0;
    int i = 0;

    if (g_connect_stage != CONNECT_STAGE_CONNECTED)
    {
        return;
    }

    count = modem_async_read(data, sizeof(data));
    if(count <= 0)
    {
        return;
    }

    for (i = 0; i < count; i++)
    {
        prepend_array(g_recv_buf, sizeof(g_recv_buf), data[i]);
    }
}

void my_frame_counter(void)
{
    g_frame++;
}

void prepend_array(unsigned char* array, unsigned int array_size, unsigned char val)
{
    unsigned int i;

    // shift right by one, last byte first (the areas overlap)
    for (i = array_size - 1; i > 0; i--)
    {
        array[i] = array[i - 1];
    }
    array[0] = val;
}

char convert_button_to_char(void)
{
    if (jo_is_input_key_down(0, JO_KEY_RIGHT))
    {
        return 'r';
    }
    else if (jo_is_input_key_down(0, JO_KEY_LEFT))
    {
        return 'l';
    }
    else if (jo_is_input_key_down(0, JO_KEY_DOWN))
    {
        return 'd';
    }
    else if (jo_is_input_key_down(0, JO_KEY_UP))
    {
        return 'u';
    }
    else if (jo_is_input_key_down(0, JO_KEY_START))
    {
        return 'S';
    }
    else if (jo_is_input_key_down(0, JO_KEY_A))
    {
        return 'A';
    }
    else if (jo_is_input_key_down(0, JO_KEY_B))
    {
        return 'B';
    }
    else if (jo_is_input_key_down(0, JO_KEY_C))
    {
        return 'C';
    }
    else if (jo_is_input_key_down(0, JO_KEY_X))
    {
        return 'X';
    }
    else if (jo_is_input_key_down(0, JO_KEY_Y))
    {
        return 'Y';
    }
    else if (jo_is_input_key_down(0, JO_KEY_Z))
    {
        return 'Z';
    }
    else if (jo_is_input_key_down(0, JO_KEY_L))
    {
        return 'L';
    }
    else if (jo_is_input_key_down(0, JO_KEY_R))
    {
        return 'R';
    }

    return 0;
}

/*
** END OF FILE
*/
