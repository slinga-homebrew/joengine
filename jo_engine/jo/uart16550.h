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

/**
 * saturn_uart16550.h - 16550 UART Driver for Saturn NetLink Modem
 *
 * The Saturn NetLink modem (MK-80118) exposes a 16550-compatible UART on
 * the A-bus (cartridge slot). The modem contains a Rockwell L39 controller
 * (6502-based) connected to an RC288DPi V.34 data pump. The L39 presents
 * standard Hayes AT commands over the UART interface — no proprietary
 * protocol is needed.
 *
 * IMPORTANT: Two Saturn-specific quirks are required for correct operation:
 *
 * 1. SMPC command 0x0A (NEON) must be sent to power on the modem before
 *    any register access. Without this, the hardware is unpowered.
 *    Call saturn_netlink_smpc_enable() before using any UART functions.
 *
 * 2. After each register read or write, 0xFF must be written to address
 *    0x2582503D. The purpose is undocumented but required on real hardware.
 *    This is handled automatically by saturn_uart_reg_read/write().
 *
 * Register base: 0x25895001 (stride 4, odd-byte addresses)
 * Interrupt: SCU External Interrupt 12 (vector 0x5C)
 *
 * Sources:
 *   - Yabause/Kronos netlink.c: register map and AT command handling
 *     https://github.com/Yabause/yabause/blob/master/yabause/src/netlink.c
 *   - CyberWarriorX (Theo Berkau) on SegaXtreme: SMPC enable + quirk addr
 *     https://segaxtreme.net/threads/yabause-netlink-code.24153/
 *   - SegaXtreme NetLink ROM dumps thread: L39 and hardware details
 *     https://segaxtreme.net/threads/netlink-rom-dumps.24942/
 *   - Yabause Wiki SMPC page: command 0x0A = NEON, 0x0B = NEOFF
 *     http://wiki.yabause.org/index.php5?title=SMPC
 */

/** @file uart16550.h
 *  @author Farkus, port by Slinga
 *
 *  @brief Dial-up Modem UART
 *  @bug
 */

#ifndef __JO_UART16550_H__
#define __JO_UART16550_H__


#include <stdint.h>
#include <stdbool.h>

/* =========================================================================
 * UART Instance — configurable base address and stride
 * ========================================================================= */

typedef struct {
    uint32_t base;    /* Register base address (e.g. 0x25895001) */
    uint32_t stride;  /* Bytes between registers (e.g. 4) */
} saturn_uart16550_t;

/* Register indices */
#define SATURN_UART_RBR  0   /* Receive Buffer Register (read)           */
#define SATURN_UART_THR  0   /* Transmit Holding Register (write)        */
#define SATURN_UART_DLL  0   /* Divisor Latch Low (when DLAB=1)          */
#define SATURN_UART_IER  1   /* Interrupt Enable (or DLM when DLAB=1)    */
#define SATURN_UART_DLM  1   /* Divisor Latch High (when DLAB=1)         */
#define SATURN_UART_IIR  2   /* Interrupt Identification (read)          */
#define SATURN_UART_FCR  2   /* FIFO Control Register (write)            */
#define SATURN_UART_LCR  3   /* Line Control Register                    */
#define SATURN_UART_MCR  4   /* Modem Control Register                   */
#define SATURN_UART_LSR  5   /* Line Status Register                     */
#define SATURN_UART_MSR  6   /* Modem Status Register                    */
#define SATURN_UART_SCR  7   /* Scratch Register                         */

/* =========================================================================
 * Register bits
 * ========================================================================= */

/* IER - Interrupt Enable Register */
#define SATURN_UART_IER_RDA   0x01  /* RX data available / FIFO char timeout */
#define SATURN_UART_IER_THRE  0x02  /* TX holding register (FIFO) empty      */
#define SATURN_UART_IER_RLS   0x04  /* Receiver line status                  */
#define SATURN_UART_IER_MS    0x08  /* Modem status (CTS/DSR/RI/DCD change)  */

/* IIR - Interrupt Identification Register */
#define SATURN_UART_IIR_NOINT    0x01  /* No interrupt pending              */
#define SATURN_UART_IIR_ID_MASK  0x0E
#define SATURN_UART_IIR_MS       0x00  /* Modem status                      */
#define SATURN_UART_IIR_THRE     0x02  /* TX FIFO empty                     */
#define SATURN_UART_IIR_RDA      0x04  /* RX data at trigger level          */
#define SATURN_UART_IIR_RLS      0x06  /* Receiver line status              */
#define SATURN_UART_IIR_TIMEOUT  0x0C  /* RX character timeout (FIFO mode)  */

/* FCR - FIFO Control Register */
#define SATURN_UART_FCR_ENABLE   0x01  /* Enable FIFOs (16550A mode)        */
#define SATURN_UART_FCR_RXRESET  0x02  /* Reset RX FIFO                     */
#define SATURN_UART_FCR_TXRESET  0x04  /* Reset TX FIFO                     */
#define SATURN_UART_FCR_TRIG_1   0x00  /* RX interrupt trigger level        */
#define SATURN_UART_FCR_TRIG_4   0x40
#define SATURN_UART_FCR_TRIG_8   0x80
#define SATURN_UART_FCR_TRIG_14  0xC0

/* Enable + clear both FIFOs */
#define SATURN_UART_FCR_INIT \
    (SATURN_UART_FCR_ENABLE | SATURN_UART_FCR_RXRESET | SATURN_UART_FCR_TXRESET)

/* LCR - Line Control Register */
#define SATURN_UART_LCR_WLS0  0x01  /* Word Length Select bit 0 */
#define SATURN_UART_LCR_WLS1  0x02  /* Word Length Select bit 1 */
#define SATURN_UART_LCR_STB   0x04  /* Stop Bits (0=1, 1=2) */
#define SATURN_UART_LCR_PEN   0x08  /* Parity Enable */
#define SATURN_UART_LCR_EPS   0x10  /* Even Parity Select */
#define SATURN_UART_LCR_BRK   0x40  /* Break Control */
#define SATURN_UART_LCR_DLAB  0x80  /* Divisor Latch Access Bit */

/* 8N1 = WLS1|WLS0 (8-bit), no parity, 1 stop bit */
#define SATURN_UART_LCR_8N1   (SATURN_UART_LCR_WLS0 | SATURN_UART_LCR_WLS1)

/* MCR - Modem Control Register */
#define SATURN_UART_MCR_DTR   0x01  /* Data Terminal Ready */
#define SATURN_UART_MCR_RTS   0x02  /* Request To Send: the modem only feeds the
                                       RX FIFO while RTS is set (AT&K3) */
#define SATURN_UART_MCR_OUT1  0x04  /* Output 1 */
#define SATURN_UART_MCR_OUT2  0x08  /* Output 2 (enables interrupts) */
#define SATURN_UART_MCR_LOOP  0x10  /* Loopback mode */

/* LSR - Line Status Register */
#define SATURN_UART_LSR_DR    0x01  /* Data Ready */
#define SATURN_UART_LSR_OE    0x02  /* Overrun Error */
#define SATURN_UART_LSR_PE    0x04  /* Parity Error */
#define SATURN_UART_LSR_FE    0x08  /* Framing Error */
#define SATURN_UART_LSR_BI    0x10  /* Break Interrupt */
#define SATURN_UART_LSR_THRE  0x20  /* THR Empty (in FIFO mode: TX FIFO empty) */
#define SATURN_UART_LSR_TEMT  0x40  /* Transmitter Empty */
#define SATURN_UART_LSR_ERR   0x80  /* Error in FIFO */

#define SATURN_UART_LSR_ERRORS \
    (SATURN_UART_LSR_OE | SATURN_UART_LSR_PE | SATURN_UART_LSR_FE | SATURN_UART_LSR_BI)

/* MSR - Modem Status Register (driven by the modem firmware) */
#define SATURN_UART_MSR_DCTS  0x01  /* Delta CTS */
#define SATURN_UART_MSR_DDSR  0x02  /* Delta DSR */
#define SATURN_UART_MSR_TERI  0x04  /* Trailing Edge RI */
#define SATURN_UART_MSR_DDCD  0x08  /* Delta DCD */
#define SATURN_UART_MSR_CTS   0x10  /* Clear To Send (AT&K3): the modem drops it
                                       when 362 bytes are queued for the line
                                       and raises it again below 150 */
#define SATURN_UART_MSR_DSR   0x20  /* Data Set Ready */
#define SATURN_UART_MSR_RI    0x40  /* Ring Indicator */
#define SATURN_UART_MSR_DCD   0x80  /* Data Carrier Detect (follows carrier, AT&C1) */

/** Depth of the TX and RX FIFOs in 16550A (FIFO) mode */
#define SATURN_UART_FIFO_DEPTH  16

/* =========================================================================
 * Divisors
 *
 * The NetLink firmware only recognises these divisor values (1.8432 MHz
 * reference). It uses them to pace the emulated UART; ANY OTHER VALUE IS
 * TREATED AS 2400 BPS. In the modem's default buffered/error-correcting mode
 * (&Q5) the Saturn-side rate is independent of the phone-line rate.
 * ========================================================================= */

#define SATURN_UART_DIVISOR_300      384
#define SATURN_UART_DIVISOR_600      192
#define SATURN_UART_DIVISOR_1200      96
#define SATURN_UART_DIVISOR_2400      48
#define SATURN_UART_DIVISOR_4800      24
#define SATURN_UART_DIVISOR_7200      16
#define SATURN_UART_DIVISOR_9600      12
#define SATURN_UART_DIVISOR_12800      9
#define SATURN_UART_DIVISOR_14400      8
#define SATURN_UART_DIVISOR_19200      6
#define SATURN_UART_DIVISOR_28800      4
#define SATURN_UART_DIVISOR_38400      3
#define SATURN_UART_DIVISOR_57600      2
#define SATURN_UART_DIVISOR_115200     1

void saturn_netlink_smpc_enable(void);
bool saturn_uart_detect(const saturn_uart16550_t* uart);
void saturn_uart_init(const saturn_uart16550_t* uart, uint16_t divisor);
void saturn_uart_set_divisor(const saturn_uart16550_t* uart, uint16_t divisor);
void saturn_uart_flush_rx(const saturn_uart16550_t* uart);
bool saturn_uart_puts(const saturn_uart16550_t* uart, const char* str);
bool saturn_uart_rx_ready(const saturn_uart16550_t* uart);
bool saturn_uart_tx_ready(const saturn_uart16550_t* uart);
uint8_t saturn_uart_reg_read(const saturn_uart16550_t* uart, int reg);
void saturn_uart_reg_write(const saturn_uart16550_t* uart, int reg, uint8_t val);
bool saturn_uart_putc(const saturn_uart16550_t* uart, uint8_t c);
uint8_t saturn_uart_getc(const saturn_uart16550_t* uart);
int saturn_uart_getc_timeout(const saturn_uart16550_t* uart, uint32_t timeout);

/**
 * Non-blocking burst write.
 *
 * If the TX FIFO is empty (LSR.THRE) and, when check_cts is true, the modem
 * is asserting CTS, writes up to SATURN_UART_FIFO_DEPTH bytes in one go.
 * Never waits.
 *
 * @return number of bytes written (0 if the FIFO was busy or CTS was low)
 */
int saturn_uart_write_burst(const saturn_uart16550_t* uart,
                            const uint8_t* data, int len, bool check_cts);


#endif /* !__JO_UART16550_H__ */

/*
** END OF FILE
*/

