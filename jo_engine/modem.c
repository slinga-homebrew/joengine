/*
** Jo Sega Saturn Engine
** Copyright (c) 2012-2025, Johannes Fetz (johannesfetz@gmail.com)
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
** THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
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
#include <jo/uart16550.h>
#include <jo/modem.h>


/* Last received response for debugging */
static char modem_last_response[MODEM_LINE_MAX];
static int modem_last_response_len;
static unsigned int modem_connect_rate;   /* from the last CONNECT line */

/* Non-blocking operation (see modem_async_poll()) */
typedef enum {
    MODEM_OP_NONE = 0,
    MODEM_OP_COMMAND,        /* waiting for the final result of an AT command */
    MODEM_OP_HANGUP_DTR_LOW, /* hang-up: DTR held low (AT&D2 hangs up)         */
    MODEM_OP_HANGUP_DTR_WAIT,/* hang-up: DTR back up, waiting for DCD to fall  */
    MODEM_OP_HANGUP_DRAIN,   /* hang-up: waiting for the TX FIFO to empty      */
    MODEM_OP_HANGUP_GUARD,   /* hang-up: silence before "+++" (S12)            */
    MODEM_OP_HANGUP_ESCAPE   /* hang-up: "+++" sent, waiting for the OK        */
} modem_op_t;

static struct {
    modem_op_t   op;
    unsigned int deadline;   /* VBLANK count when the current phase times out */
    char         line[MODEM_LINE_MAX];
    int          line_len;
} modem_async_op;

static inline int modem_read_line(const saturn_uart16550_t* uart,
                                   char* buf, int max_len, uint32_t timeout);
static inline modem_result_t modem_parse_response(const char* response);
static inline void modem_escape_to_command(const saturn_uart16550_t* uart);
static inline modem_result_t modem_command_timeout(const saturn_uart16550_t* uart,
                                                    const char* cmd,
                                                    char* response_buf, int buf_len,
                                                    uint32_t timeout);
static inline modem_result_t modem_command(const saturn_uart16550_t* uart,
                                            const char* cmd,
                                            char* response_buf, int buf_len);

bool modem_is_present(void) {

    saturn_uart16550_t uart;

    return modem_get_uart(&uart);
}

bool modem_get_uart(saturn_uart16550_t* uart) {

    if(!uart) {
        return false;
    }

    saturn_netlink_smpc_enable();

    /* Try both known NetLink base addresses */
    static const struct { uint32_t base; uint32_t stride; } addrs[] = {
              { 0x25895001, 4 },
              { 0x04895001, 4 },
          };
    
    for (unsigned int i = 0; i < sizeof(addrs)/sizeof(addrs[0]); i++) {
        uart->base = addrs[i].base;
        uart->stride = addrs[i].stride;
        
        if (saturn_uart_detect(uart)) {
                return true;
        }
    }

    return false;
}

/**
 * Initialize modem with standard settings.
 */
modem_result_t modem_init(const saturn_uart16550_t* uart) {
    char buf[MODEM_LINE_MAX];

    if (modem_command(uart, "ATZ", buf, sizeof(buf)) != MODEM_OK)
        return MODEM_ERROR;
    if (modem_command(uart, "ATE0", buf, sizeof(buf)) != MODEM_OK)
        return MODEM_ERROR;
    if (modem_command(uart, "ATX3", buf, sizeof(buf)) != MODEM_OK)
        return MODEM_ERROR;
    if (modem_command(uart, "ATV1", buf, sizeof(buf)) != MODEM_OK)
        return MODEM_ERROR;
    /* Enable RTS/CTS hardware flow control */
    if (modem_command(uart, "AT&K3", buf, sizeof(buf)) != MODEM_OK)
        return MODEM_ERROR;

    return MODEM_OK;
}

/**
 * Probe modem: init UART at 9600, settle, flush, send AT and check for OK.
 * Encapsulates the full wake-up sequence needed after SMPC power-on.
 * Returns MODEM_OK if modem responds, MODEM_TIMEOUT_ERR otherwise.
 */
modem_result_t modem_probe(const saturn_uart16550_t* uart) {
    char buf[MODEM_LINE_MAX];
    int len;

    /* Init UART at 14,400 baud (Japanese NetLink ceiling) */
    saturn_uart_init(uart, MODEM_BAUD_14400);

    /* L39 settle — controller boots from EEPROM after SMPC power-on */
    for (volatile uint32_t d = 0; d < MODEM_SETTLE_CYCLES; d++);

    /* Flush stale RX data */
    saturn_uart_flush_rx(uart);

    /* Send AT and wait for OK */
    saturn_uart_puts(uart, "AT\r");

    len = modem_read_line(uart, buf, sizeof(buf), MODEM_PROBE_TIMEOUT);
    if (len < 0) return MODEM_TIMEOUT_ERR;

    if (modem_parse_response(buf) == MODEM_OK)
        return MODEM_OK;

    /* First line might be echo ("AT") — try second line */
    len = modem_read_line(uart, buf, sizeof(buf), MODEM_PROBE_TIMEOUT);
    if (len < 0) return MODEM_TIMEOUT_ERR;

    if (modem_parse_response(buf) == MODEM_OK)
        return MODEM_OK;

    return MODEM_TIMEOUT_ERR;
}

/* Build "ATDT<number>" in cmd (size bytes); false if it does not fit */
static bool modem_build_dial_command(char* cmd, unsigned int size, const char* number) {
    static const char prefix[] = "ATDT";
    unsigned int i = 0;

    if (!number) return false;
    for (; prefix[i]; i++) cmd[i] = prefix[i];
    for (; *number; number++) {
        if (i >= size - 1) return false;
        cmd[i++] = *number;
    }
    cmd[i] = '\0';
    return true;
}

/**
 * Dial a number with caller-supplied timeout.
 * The timeout must be long enough for the modem to connect (~30s typical).
 */
modem_result_t modem_dial(const saturn_uart16550_t* uart,
                          const char* number,
                          uint32_t timeout) {
    char cmd[64];
    char buf[MODEM_LINE_MAX];
    if (!modem_build_dial_command(cmd, sizeof(cmd), number)) return MODEM_ERROR;
    return modem_command_timeout(uart, cmd, buf, sizeof(buf), timeout);
}

/**
 * Hang up.
 */
modem_result_t modem_hangup(const saturn_uart16550_t* uart) {
    char buf[MODEM_LINE_MAX];

    if (modem_carrier_detected(uart)) {
        modem_set_dtr(uart, false);
        for (volatile uint32_t i = 0; i < MODEM_DTR_DROP_CYCLES; i++);
        modem_set_dtr(uart, true);
        for (uint32_t i = 0; i < MODEM_TIMEOUT_LONG && modem_carrier_detected(uart); i++);
        if (modem_carrier_detected(uart))
            modem_escape_to_command(uart);   /* AT&D0: DTR ignored */
        saturn_uart_flush_rx(uart);          /* OK / NO CARRIER from the hang-up */
    }
    return modem_command(uart, "ATH0", buf, sizeof(buf));
}

void modem_set_dtr(const saturn_uart16550_t* uart, bool on) {
    saturn_uart_reg_write(uart, SATURN_UART_MCR,
        (on ? SATURN_UART_MCR_DTR : 0) | SATURN_UART_MCR_RTS | SATURN_UART_MCR_OUT2);
}

unsigned int modem_get_connect_rate(void) {
    return modem_connect_rate;
}

/**
 * Flush any pending input from modem.
 */

void modem_flush_input(const saturn_uart16550_t* uart) {
    saturn_uart_flush_rx(uart);
}

bool modem_recv_ready(const saturn_uart16550_t* uart) {
    return saturn_uart_rx_ready(uart);
}
 
uint8_t modem_recv_byte(const saturn_uart16550_t* uart) {    
    return (uint8_t)saturn_uart_reg_read(uart, SATURN_UART_RBR);
}
  
int modem_send_bytes(const saturn_uart16550_t* uart, const uint8_t* data, int len) {
    int sent = 0;
    uint32_t timeout = 200000;

    while (sent < len) {
        int n = saturn_uart_write_burst(uart, data + sent, len - sent, true);
        if (n > 0) {
            sent += n;
            timeout = 200000;
        } else if (--timeout == 0) {
            break;
        }
    }
    return sent;
}

modem_result_t modem_send_command(const saturn_uart16550_t* uart, const char* cmd,
                                  uint32_t timeout) {
    char buf[MODEM_LINE_MAX];
    return modem_command_timeout(uart, cmd, buf, sizeof(buf), timeout);
}

bool modem_carrier_detected(const saturn_uart16550_t* uart) {
    return (saturn_uart_reg_read(uart, SATURN_UART_MSR) & SATURN_UART_MSR_DCD) != 0;
}

bool modem_clear_to_send(const saturn_uart16550_t* uart) {
    return (saturn_uart_reg_read(uart, SATURN_UART_MSR) & SATURN_UART_MSR_CTS) != 0;
}

/* =========================================================================
 * Non-blocking transfers: single-producer/single-consumer ring buffers
 * ========================================================================= */

#if (MODEM_ASYNC_RX_SIZE & (MODEM_ASYNC_RX_SIZE - 1)) || \
    (MODEM_ASYNC_TX_SIZE & (MODEM_ASYNC_TX_SIZE - 1))
#error "MODEM_ASYNC_RX_SIZE and MODEM_ASYNC_TX_SIZE must be powers of two"
#endif

/* Upper bound on RX FIFO reads per modem_service() call */
#define MODEM_SERVICE_RX_MAX  256

static uint8_t modem_rx_ring[MODEM_ASYNC_RX_SIZE];
static uint8_t modem_tx_ring[MODEM_ASYNC_TX_SIZE];
/* head = next write, tail = next read; free-running, masked on access */
static volatile uint32_t modem_rx_head, modem_rx_tail;
static volatile uint32_t modem_tx_head, modem_tx_tail;

void modem_async_reset(void) {
    modem_rx_head = modem_rx_tail = 0;
    modem_tx_head = modem_tx_tail = 0;
}

int modem_async_rx_available(void) {
    return (int)(modem_rx_head - modem_rx_tail);
}

int modem_async_tx_pending(void) {
    return (int)(modem_tx_head - modem_tx_tail);
}

int modem_async_tx_free(void) {
    return MODEM_ASYNC_TX_SIZE - modem_async_tx_pending();
}

int modem_async_write(const uint8_t* data, int len) {
    int n = 0;
    uint32_t head = modem_tx_head;

    if (!data) return 0;
    /* no data during a hang-up (the +++ fallback needs silence) */
    if (modem_async_op.op >= MODEM_OP_HANGUP_DTR_LOW) return 0;
    while (n < len && (head - modem_tx_tail) < MODEM_ASYNC_TX_SIZE) {
        modem_tx_ring[head & (MODEM_ASYNC_TX_SIZE - 1)] = data[n++];
        head++;
    }
    modem_tx_head = head;   /* publish after the bytes are stored */
    return n;
}

int modem_async_read(uint8_t* buf, int max_len) {
    int n = 0;
    uint32_t tail = modem_rx_tail;

    if (!buf) return 0;
    while (n < max_len && tail != modem_rx_head) {
        buf[n++] = modem_rx_ring[tail & (MODEM_ASYNC_RX_SIZE - 1)];
        tail++;
    }
    modem_rx_tail = tail;
    return n;
}

int modem_service(const saturn_uart16550_t* uart) {
    int status = 0;
    int reads = 0;
    uint32_t head = modem_rx_head;
    uint8_t lsr = saturn_uart_reg_read(uart, SATURN_UART_LSR);
    uint8_t msr;

    /* RX: drain the FIFO while there is room in the ring. Leaving bytes in
     * the FIFO when the ring is full is safe: the modem keeps the rest. */
    while ((lsr & SATURN_UART_LSR_DR) && reads < MODEM_SERVICE_RX_MAX) {
        if ((head - modem_rx_tail) >= MODEM_ASYNC_RX_SIZE) {
            status |= MODEM_SERVICE_RX_FULL;
            break;
        }
        if (lsr & SATURN_UART_LSR_ERRORS) {
            status |= MODEM_SERVICE_LINE_ERROR;
        }
        modem_rx_ring[head & (MODEM_ASYNC_RX_SIZE - 1)] =
            saturn_uart_reg_read(uart, SATURN_UART_RBR);
        head++;
        reads++;
        lsr = saturn_uart_reg_read(uart, SATURN_UART_LSR);
    }
    if (reads) {
        modem_rx_head = head;
        status |= MODEM_SERVICE_RX;
    }

    msr = saturn_uart_reg_read(uart, SATURN_UART_MSR);
    if (!(msr & SATURN_UART_MSR_DCD)) {
        status |= MODEM_SERVICE_NO_CARRIER;
    }

    /* TX: one burst of up to 16 bytes into the empty FIFO, if CTS allows */
    if (modem_tx_head != modem_tx_tail && (lsr & SATURN_UART_LSR_THRE)) {
        if (!(msr & SATURN_UART_MSR_CTS)) {
            status |= MODEM_SERVICE_CTS_LOW;
        } else {
            uint32_t tail = modem_tx_tail;
            int n = 0;
            while (n < SATURN_UART_FIFO_DEPTH && tail != modem_tx_head) {
                saturn_uart_reg_write(uart, SATURN_UART_THR,
                    modem_tx_ring[tail & (MODEM_ASYNC_TX_SIZE - 1)]);
                tail++;
                n++;
            }
            modem_tx_tail = tail;
            status |= MODEM_SERVICE_TX;
        }
    }

    return status;
}

/* =========================================================================
 * Non-blocking AT commands, dialing and hang-up
 * ========================================================================= */

#define MODEM_ASYNC_HANGUP_FRAMES  (5 * 60)  /* each hang-up phase gives up after ~5 s */

static unsigned int modem_async_now(void) {
    return jo_core_get_vblank_count();
}

/* true once the VBLANK count reached t (wrap-safe) */
static bool modem_async_expired(unsigned int t) {
    return (int)(modem_async_now() - t) >= 0;
}

/* DTR low time: the firmware samples DTR every 10 ms and hangs up after
 * S25 (5 = 50 ms); hold it for ~100 ms */
static unsigned int modem_async_dtr_frames(void) {
    return (unsigned int)(jo_core_get_refresh_rate() / 10 + 1);
}

/* S12 guard time (1 s by default) plus a margin, in frames */
static unsigned int modem_async_guard_frames(void) {
    return (unsigned int)(jo_core_get_refresh_rate() * 5 / 4);
}

static void modem_async_discard_rx(void) {
    modem_rx_tail = modem_rx_head;
    modem_async_op.line_len = 0;
}

/* Consume received bytes up to and including the first final result line.
 * Bytes after it (e.g. data behind CONNECT) stay in the RX ring. */
static modem_result_t modem_async_read_result(void) {
    uint32_t tail = modem_rx_tail;
    modem_result_t result = MODEM_IN_PROGRESS;

    while (tail != modem_rx_head) {
        char c = (char)modem_rx_ring[tail & (MODEM_ASYNC_RX_SIZE - 1)];
        tail++;
        if (c == '\r' || c == '\n') {
            if (modem_async_op.line_len > 0) {
                modem_async_op.line[modem_async_op.line_len] = '\0';
                modem_async_op.line_len = 0;
                result = modem_parse_response(modem_async_op.line);
                if (result != MODEM_UNKNOWN) break;   /* echo or info line otherwise */
                result = MODEM_IN_PROGRESS;
            }
        } else if (modem_async_op.line_len < MODEM_LINE_MAX - 1) {
            modem_async_op.line[modem_async_op.line_len++] = c;
        }
    }
    modem_rx_tail = tail;
    return result;
}

/* Queue "<cmd>\r" and switch to waiting for its result */
static bool modem_async_start_command(const char* cmd, unsigned int timeout_frames) {
    int len = jo_strlen(cmd);

    if (modem_async_tx_free() < len + 1) return false;
    modem_async_discard_rx();
    modem_async_op.op = MODEM_OP_COMMAND;   /* before writing: writes are allowed */
    modem_async_write((const uint8_t*)cmd, len);
    modem_async_write((const uint8_t*)"\r", 1);
    modem_async_op.deadline = modem_async_now() + timeout_frames;
    return true;
}

bool modem_async_busy(void) {
    return modem_async_op.op != MODEM_OP_NONE;
}

bool modem_async_command(const saturn_uart16550_t* uart, const char* cmd,
                         unsigned int timeout_frames) {
    (void)uart;
    if (!cmd || modem_async_busy()) return false;
    return modem_async_start_command(cmd, timeout_frames);
}

bool modem_async_dial(const saturn_uart16550_t* uart, const char* number,
                      unsigned int timeout_frames) {
    char cmd[MODEM_LINE_MAX];

    if (!modem_build_dial_command(cmd, sizeof(cmd), number)) return false;
    return modem_async_command(uart, cmd, timeout_frames);
}

bool modem_async_cancel(const saturn_uart16550_t* uart) {
    (void)uart;
    if (modem_async_op.op != MODEM_OP_COMMAND) return false;
    /* any character aborts a dial; the result line then ends the command */
    return modem_async_write((const uint8_t*)"\r", 1) == 1;
}

bool modem_async_hangup(const saturn_uart16550_t* uart) {
    if (modem_async_busy()) return false;

    if (!modem_carrier_detected(uart)) {
        /* no carrier: the modem is already in command mode */
        modem_tx_tail = modem_tx_head;
        return modem_async_start_command("ATH0", MODEM_ASYNC_COMMAND_FRAMES);
    }

    /* drop queued data and lower DTR: with AT&D2 (default) the modem hangs up */
    modem_tx_tail = modem_tx_head;
    modem_set_dtr(uart, false);
    modem_async_op.op = MODEM_OP_HANGUP_DTR_LOW;
    modem_async_op.deadline = modem_async_now() + modem_async_dtr_frames();
    return true;
}

modem_result_t modem_async_poll(const saturn_uart16550_t* uart) {
    modem_result_t result;

    if (modem_async_op.op == MODEM_OP_NONE) return MODEM_UNKNOWN;

    modem_service(uart);

    switch (modem_async_op.op) {
    case MODEM_OP_COMMAND:
        result = modem_async_read_result();
        if (result != MODEM_IN_PROGRESS) {
            modem_async_op.op = MODEM_OP_NONE;
            return result;
        }
        break;

    case MODEM_OP_HANGUP_DTR_LOW:
        if (modem_async_expired(modem_async_op.deadline)) {
            modem_set_dtr(uart, true);
            modem_async_op.op = MODEM_OP_HANGUP_DTR_WAIT;
            modem_async_op.deadline = modem_async_now() + MODEM_ASYNC_HANGUP_FRAMES;
        }
        return MODEM_IN_PROGRESS;

    case MODEM_OP_HANGUP_DTR_WAIT:
        if (!modem_carrier_detected(uart)) {
            /* on hook; ATH0 discards the hang-up's result line and confirms */
            modem_async_op.op = MODEM_OP_NONE;
            if (!modem_async_start_command("ATH0", MODEM_ASYNC_COMMAND_FRAMES))
                return MODEM_ERROR;
            return MODEM_IN_PROGRESS;
        }
        if (modem_async_expired(modem_async_op.deadline)) {
            /* DTR ignored (AT&D0): fall back to the +++ escape */
            modem_async_op.op = MODEM_OP_HANGUP_DRAIN;
            modem_async_op.deadline = modem_async_now() + MODEM_ASYNC_HANGUP_FRAMES;
        }
        return MODEM_IN_PROGRESS;

    case MODEM_OP_HANGUP_DRAIN:
        /* the guard time starts once the modem has read the last byte */
        if (saturn_uart_reg_read(uart, SATURN_UART_LSR) & SATURN_UART_LSR_THRE) {
            modem_async_op.op = MODEM_OP_HANGUP_GUARD;
            modem_async_op.deadline = modem_async_now() + modem_async_guard_frames();
        }
        else if (modem_async_expired(modem_async_op.deadline)) {
            modem_async_op.op = MODEM_OP_NONE;
            return MODEM_TIMEOUT_ERR;
        }
        return MODEM_IN_PROGRESS;

    case MODEM_OP_HANGUP_GUARD:
        /* after the guard time, send the escape in one burst into the empty
         * FIFO (if it isn't empty, try again next frame) */
        if (modem_async_expired(modem_async_op.deadline) &&
            saturn_uart_write_burst(uart, (const uint8_t*)"+++", 3, false) == 3) {
            modem_async_discard_rx();
            modem_async_op.op = MODEM_OP_HANGUP_ESCAPE;
            /* the modem answers OK after another guard time of silence */
            modem_async_op.deadline = modem_async_now() + modem_async_guard_frames()
                                      + MODEM_ASYNC_HANGUP_FRAMES;
        }
        return MODEM_IN_PROGRESS;

    case MODEM_OP_HANGUP_ESCAPE:
        result = modem_async_read_result();
        if (result != MODEM_IN_PROGRESS) {
            /* OK (escaped) or NO CARRIER (line dropped): in command mode now */
            modem_async_op.op = MODEM_OP_NONE;
            if (!modem_async_start_command("ATH0", MODEM_ASYNC_COMMAND_FRAMES))
                return MODEM_ERROR;
            return MODEM_IN_PROGRESS;
        }
        break;

    default:
        modem_async_op.op = MODEM_OP_NONE;
        return MODEM_ERROR;
    }

    if (modem_async_expired(modem_async_op.deadline)) {
        modem_async_op.op = MODEM_OP_NONE;
        return MODEM_TIMEOUT_ERR;
    }
    return MODEM_IN_PROGRESS;
}

/**
 * Read a line from modem until CR/LF or timeout
 * @return number of characters read, or -1 on timeout
 */
static inline int modem_read_line(const saturn_uart16550_t* uart,
                                  char* buf, int max_len, uint32_t timeout) {
    int idx = 0;
    while (idx < max_len - 1) {
        int c = saturn_uart_getc_timeout(uart, timeout);
        if (c < 0) {
            buf[idx] = '\0';
            return (idx > 0) ? idx : -1;
        }
        if (c == '\r' || c == '\n') {
            if (idx > 0) {  /* Ignore leading CR/LF */
                buf[idx] = '\0';
                return idx;
            }
        } else {
            buf[idx++] = (char)c;
        }
    }
    buf[idx] = '\0';
    return idx;
}

/* true if s starts with prefix p */
static inline bool modem_starts_with(const char* s, const char* p) {
    while (*p) {
        if (*s++ != *p++) return false;
    }
    return true;
}

/* NetLink numeric (ATV0) CONNECT codes -> rate (ROM table 6CFC/6D78) */
static unsigned int modem_numeric_connect_rate(int code) {
    switch (code) {
        case 9:  return 600;   case 5:  return 1200;
        case 10: return 2400;  case 11: return 4800;  case 13: return 7200;
        case 12: return 9600;  case 14: return 12000; case 15: return 14400;
        case 59: return 16800; case 16: return 19200; case 61: return 21600;
        case 62: return 24000; case 63: return 26400; case 64: return 28800;
        case 17: return 38400; case 18: return 57600; case 19: return 115200;
        case 22: case 23: return 1200;   /* 75TX/1200RX, 1200TX/75RX */
        default: return 0;
    }
}

/**
 * Parse a modem response line to a result code. Only final result lines map
 * to a result; echo and informational lines (CARRIER, PROTOCOL, COMPRESSION)
 * return MODEM_UNKNOWN. Supports text (ATV1) and numeric (ATV0) responses.
 */
static inline modem_result_t modem_parse_response(const char* response) {
    int len;

    /* skip noise left in the FIFO (e.g. after power-on) */
    while (*response && (*response < ' ' || *response > '~')) response++;

    len = jo_strlen(response);
    if (len >= MODEM_LINE_MAX) len = MODEM_LINE_MAX - 1;
    jo_memcpy(modem_last_response, response, len);
    modem_last_response[len] = '\0';
    modem_last_response_len = len;

    /* Text responses (ATV1 mode), as stored in the NetLink ROM */
    if (modem_starts_with(response, "OK"))          return MODEM_OK;
    if (modem_starts_with(response, "CONNECT")) {
        unsigned int rate = 0;
        const char* p = response + 7;
        while (*p == ' ') p++;
        while (*p >= '0' && *p <= '9') rate = rate * 10 + (unsigned int)(*p++ - '0');
        modem_connect_rate = rate;   /* 0 for a bare "CONNECT" */
        return MODEM_CONNECT;
    }
    if (modem_starts_with(response, "NO CARRIER"))  return MODEM_NO_CARRIER;
    if (modem_starts_with(response, "ERROR"))       return MODEM_ERROR;
    if (modem_starts_with(response, "+FCERROR"))    return MODEM_ERROR;
    if (modem_starts_with(response, "NO DIALTONE")) return MODEM_NO_DIALTONE;
    if (modem_starts_with(response, "BUSY"))        return MODEM_BUSY;
    if (modem_starts_with(response, "NO ANSWER"))   return MODEM_NO_ANSWER;
    if (modem_starts_with(response, "RING"))        return MODEM_RING;
    if (modem_starts_with(response, "DELAYED"))     return MODEM_DELAYED;
    if (modem_starts_with(response, "BLACKLISTED")) return MODEM_BLACKLISTED;

    /* Numeric responses (ATV0 mode): the whole line is a number */
    if (len > 0 && len <= 3) {
        int code = 0;
        for (int i = 0; i < len; i++) {
            if (response[i] < '0' || response[i] > '9') return MODEM_UNKNOWN;
            code = code * 10 + (response[i] - '0');
        }
        switch (code) {
            case 0:  return MODEM_OK;
            case 2:  return MODEM_RING;
            case 3:  return MODEM_NO_CARRIER;
            case 4:  return MODEM_ERROR;
            case 6:  return MODEM_NO_DIALTONE;
            case 7:  return MODEM_BUSY;
            case 8:  return MODEM_NO_ANSWER;
            case 24: return MODEM_DELAYED;
            case 32: return MODEM_BLACKLISTED;
            case 34: return MODEM_ERROR;         /* +FCERROR */
        }
        if (code == 1 || modem_numeric_connect_rate(code)) {
            modem_connect_rate = (code == 1) ? 0 : modem_numeric_connect_rate(code);
            return MODEM_CONNECT;
        }
    }

    return MODEM_UNKNOWN;
}

/**
 * Get last response string for debugging.
 */
const char* modem_get_last_response(void) {
    return modem_last_response;
}

/**
 * Send escape sequence to return to command mode.
 */
static inline void modem_escape_to_command(const saturn_uart16550_t* uart) {
    for (volatile uint32_t i = 0; i < MODEM_GUARD_TIME; i++);
    saturn_uart_puts(uart, "+++");
    for (volatile uint32_t i = 0; i < MODEM_GUARD_TIME; i++);
}

/**
 * Send AT command and wait for response with caller-supplied timeout.
 */
static inline modem_result_t modem_command_timeout(const saturn_uart16550_t* uart,
                                                    const char* cmd,
                                                    char* response_buf, int buf_len,
                                                    uint32_t timeout) {
    saturn_uart_puts(uart, cmd);
    saturn_uart_puts(uart, "\r");

    while (1) {
        int len = modem_read_line(uart, response_buf, buf_len, timeout);
        if (len < 0) return MODEM_TIMEOUT_ERR;
        if (len == 0) continue;

        modem_result_t result = modem_parse_response(response_buf);
        if (result != MODEM_UNKNOWN) return result;
    }
}

/**
 * Send AT command and wait for response (standard timeout).
 */
static inline modem_result_t modem_command(const saturn_uart16550_t* uart,
                                            const char* cmd,
                                            char* response_buf, int buf_len) {
    return modem_command_timeout(uart, cmd, response_buf, buf_len, MODEM_TIMEOUT);
}


/*
** END OF FILE
*/
