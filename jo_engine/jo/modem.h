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
/** @file modem.h
 *  @author Farkus, port by Slinga
 *
 *  @brief NetLink dial-up modem support: detection, AT commands, blocking and
 *         non-blocking (ring-buffered) data transfers
 *  @bug Interrupt-driven operation (SCU external interrupt 12) is not wired up;
 *       call modem_service() from a per-frame callback instead
 */

#ifndef __JO_MODEM_H__
#define __JO_MODEM_H__


#include <jo/uart16550.h>

#define MODEM_TIMEOUT       2000000   /* Standard command timeout */
#define MODEM_TIMEOUT_LONG  5000000   /* Extended timeout for reset */
#define MODEM_LINE_MAX      128
#define MODEM_GUARD_TIME    3500000   /* +++ guard time: the modem needs S12 = 1 s of
                                         * silence before and after (~1.2 s here) */
#define MODEM_DTR_DROP_CYCLES 300000    /* ~100 ms DTR low: firmware needs > S25 = 50 ms */

/* Divisors accepted by the NetLink firmware (see SATURN_UART_DIVISOR_* for
 * the full list). Any other divisor is treated as 2400 bps by the modem. */
#define MODEM_BAUD_9600       SATURN_UART_DIVISOR_9600
#define MODEM_BAUD_14400      SATURN_UART_DIVISOR_14400
#define MODEM_BAUD_19200      SATURN_UART_DIVISOR_19200
#define MODEM_BAUD_28800      SATURN_UART_DIVISOR_28800   /* US modem line rate */
#define MODEM_BAUD_38400      SATURN_UART_DIVISOR_38400
#define MODEM_BAUD_57600      SATURN_UART_DIVISOR_57600
#define MODEM_BAUD_115200     SATURN_UART_DIVISOR_115200
#define MODEM_SETTLE_CYCLES   2000000   /* L39 post-init settle (~700ms) */
#define MODEM_PROBE_TIMEOUT   3000000   /* AT probe timeout (~1s) */

typedef enum {
    MODEM_OK = 0,
    MODEM_ERROR,
    MODEM_TIMEOUT_ERR,
    MODEM_CONNECT,
    MODEM_NO_CARRIER,
    MODEM_BUSY,
    MODEM_NO_DIALTONE,
    MODEM_NO_ANSWER,
    MODEM_RING,
    MODEM_UNKNOWN,          /* not a final result line (echo, CARRIER/PROTOCOL info) */
    MODEM_DELAYED,          /* dial refused: too soon after failed attempts */
    MODEM_BLACKLISTED,      /* dial refused: number blacklisted */
    MODEM_IN_PROGRESS       /* modem_async_poll(): operation still running */
} modem_result_t;

bool modem_is_present(void);
bool modem_get_uart(saturn_uart16550_t* uart);
modem_result_t modem_init(const saturn_uart16550_t* uart);
modem_result_t modem_probe(const saturn_uart16550_t* uart);
modem_result_t modem_dial(const saturn_uart16550_t* uart,
                          const char* number,
                          uint32_t timeout);
void modem_flush_input(const saturn_uart16550_t* uart);

/**
 * Hang up (blocking). Drops DTR for ~100 ms first: the NetLink's default
 * AT&D2 hangs up on a DTR drop, which needs no guard times and also works
 * after ATS2=128. Falls back to "+++" and ATH0 if the carrier stays up.
 */
modem_result_t modem_hangup(const saturn_uart16550_t* uart);

/**
 * Set the DTR line (MCR bit 0); RTS and OUT2 stay on. With the default AT&D2
 * a DTR drop longer than S25 (50 ms) during a call hangs up. Keep RTS on: the
 * NetLink resets its host interface when DTR and RTS are both low.
 */
void modem_set_dtr(const saturn_uart16550_t* uart, bool on);

bool modem_recv_ready(const saturn_uart16550_t* uart);
uint8_t modem_recv_byte(const saturn_uart16550_t* uart);

/**
 * Blocking send. Fills the 16-byte TX FIFO in bursts and waits for CTS
 * (AT&K3) between bursts.
 * @return number of bytes sent (less than len on timeout)
 */
int modem_send_bytes(const saturn_uart16550_t* uart, const uint8_t* data, int len);

/**
 * Send an AT command (without the trailing CR) and wait for the final result.
 * e.g. modem_send_command(&uart, "ATS2=128", MODEM_TIMEOUT) disables the +++
 * escape for binary data (modem_hangup() then can't escape to command mode).
 */
modem_result_t modem_send_command(const saturn_uart16550_t* uart, const char* cmd,
                                  uint32_t timeout);

/**
 * Rate from the last CONNECT result ("CONNECT 28800" -> 28800, numeric codes
 * too), or 0 if it had none. With the default ATW0 the NetLink reports the
 * serial (DTE) rate here; send ATW2 to get the phone-line rate instead.
 * The NetLink's line rate tops out at 28800.
 */
unsigned int modem_get_connect_rate(void);

/** True while the modem asserts DCD (carrier present, AT&C1 default). */
bool modem_carrier_detected(const saturn_uart16550_t* uart);

/** True while the modem asserts CTS (it can accept more data, AT&K3). */
bool modem_clear_to_send(const saturn_uart16550_t* uart);

/* =========================================================================
 * Non-blocking (asynchronous) transfers
 *
 * modem_async_write() and modem_async_read() only touch RAM ring buffers and
 * never wait. modem_service() moves data between those buffers and the UART:
 * call it at least once per frame, for example with
 * jo_core_add_callback(), and more often for more throughput. It never blocks:
 *   - RX: drains the 16-byte RX FIFO into the RX ring. If the ring is full
 *     it stops reading; the modem then holds further data in its own buffer
 *     (it only refills the FIFO when there is room), so nothing is lost.
 *   - TX: when the TX FIFO is empty and CTS is asserted, writes one burst of
 *     up to 16 bytes from the TX ring.
 * Each call sends at most one 16-byte burst, so calling it once per frame
 * at 60 Hz caps TX at about 960 bytes/s. For more, raise the UART rate
 * (MODEM_BAUD_57600/115200) and call modem_service() several times per frame.
 *
 * modem_service() takes no locks, but there is one producer and one consumer
 * per ring, so it can also be called from an interrupt handler (with
 * IER/OUT2 enabled) as long as only one context calls it.
 * ========================================================================= */

#ifndef MODEM_ASYNC_RX_SIZE
#define MODEM_ASYNC_RX_SIZE   1024      /* bytes, must be a power of two */
#endif
#ifndef MODEM_ASYNC_TX_SIZE
#define MODEM_ASYNC_TX_SIZE   1024      /* bytes, must be a power of two */
#endif

/* modem_service() status bits */
#define MODEM_SERVICE_RX           0x01  /* received at least one byte       */
#define MODEM_SERVICE_TX           0x02  /* wrote at least one byte          */
#define MODEM_SERVICE_LINE_ERROR   0x04  /* overrun/parity/framing/break seen */
#define MODEM_SERVICE_RX_FULL      0x08  /* RX ring full, data left in modem  */
#define MODEM_SERVICE_CTS_LOW      0x10  /* TX pending but modem holds CTS low */
#define MODEM_SERVICE_NO_CARRIER   0x20  /* DCD is low                        */

/** Empty both ring buffers (does not touch the UART). */
void modem_async_reset(void);

/** Move data between the UART and the ring buffers. Never blocks. */
int modem_service(const saturn_uart16550_t* uart);

/** Queue bytes for sending. @return number of bytes queued (may be < len) */
int modem_async_write(const uint8_t* data, int len);

/** Take received bytes. @return number of bytes copied (0 if none) */
int modem_async_read(uint8_t* buf, int max_len);

/** Bytes waiting in the RX ring. */
int modem_async_rx_available(void);

/** Bytes still waiting in the TX ring. */
int modem_async_tx_pending(void);

/** Free space in the TX ring. */
int modem_async_tx_free(void);

/* =========================================================================
 * Non-blocking AT commands, dialing and hang-up
 *
 * One operation runs at a time. Start it, then call modem_async_poll() once
 * per frame (it calls modem_service() itself) until it returns something
 * other than MODEM_IN_PROGRESS: that is the final result (MODEM_OK,
 * MODEM_CONNECT, MODEM_NO_CARRIER, MODEM_TIMEOUT_ERR...). Timeouts are in
 * frames (VBLANKs: 60 per second in NTSC, 50 in PAL).
 *
 * Starting a command discards unread received bytes (in command mode they
 * are only modem responses). After MODEM_CONNECT, data that arrived right
 * behind the CONNECT line stays in the RX ring for modem_async_read().
 * ========================================================================= */

#define MODEM_ASYNC_COMMAND_FRAMES  (5 * 60)   /* typical AT command timeout */
#define MODEM_ASYNC_DIAL_FRAMES     (60 * 60)  /* the modem itself waits S7 = 50 s */

/**
 * Start an AT command (without the trailing CR), e.g. "ATZ" or "ATS2=128".
 * @return false if another operation is running or the TX ring is full
 */
bool modem_async_command(const saturn_uart16550_t* uart, const char* cmd,
                         unsigned int timeout_frames);

/** Start dialing (ATDT<number>). The final result is usually MODEM_CONNECT. */
bool modem_async_dial(const saturn_uart16550_t* uart, const char* number,
                      unsigned int timeout_frames);

/**
 * Abort a dial in progress: the modem stops dialing when it receives any
 * character. Keep polling: the dial then ends with MODEM_NO_CARRIER (or OK).
 * @return false if no command is running
 */
bool modem_async_cancel(const saturn_uart16550_t* uart);

/**
 * Start hanging up. With a carrier: drops queued TX data and lowers DTR for
 * ~100 ms (AT&D2, the NetLink default, hangs up), then waits for DCD to fall
 * and sends ATH0 to confirm command mode. If the carrier is still up after
 * ~5 s (e.g. AT&D0) it falls back to the S12 guard time (1 s), "+++", OK,
 * ATH0; that fallback can't escape if S2 >= 128 (ATS2=128). Without a carrier
 * it sends ATH0 straight away. Don't queue data while it runs
 * (modem_async_write() refuses).
 * @return false if another operation is running
 */
bool modem_async_hangup(const saturn_uart16550_t* uart);

/** True while a command, dial or hang-up is running. */
bool modem_async_busy(void);

/**
 * Advance the running operation.
 * @return MODEM_IN_PROGRESS while it runs, then its final result (once);
 *         MODEM_UNKNOWN when nothing is running
 */
modem_result_t modem_async_poll(const saturn_uart16550_t* uart);

/** Last result line received from the modem (e.g. "CONNECT 28800"). */
const char* modem_get_last_response(void);


#endif /* !__JO_MODEM_H__ */

/*
** END OF FILE
*/

