#include "uart16550.h"
#include "drivers/serial/serial.h"
#include <asm/io.h>
#include <asm/cpu.h>
#include <asm/idt.h>
#include <asm/ioapic.h>
#include <asm/lapic.h>
#include <asm/pic.h>
#include "lib/sync/spinlock/spinlock.h"
#include <stddef.h>

static const uint16_t port_addr_table[4] = {
    0x3F8, // COM1
    0x2F8, // COM2
    0x3E8, // COM3
    0x2E8, // COM4
};

// Флаги успешной инициализации портов: 0=COM1, 1=COM2, 2=COM3, 3=COM4
static bool ready_flags[4] = {false, false, false, false};

// Имена портов в /dev
static const char *const dev_names[4] = {"serial", "serial2", "serial3", "serial4"};

// Переводит номер порта (UART_COM1..UART_COM4, т.е. 1..4) в индекс массива (0..3).
// Возвращает -1, если номер неизвестен.
static int port_index(uint16_t uart_id)
{
    if (uart_id < 1 || uart_id > 4)
        return -1; // неизвестный порт

    return (int)uart_id - 1;
}

// Переводит номер порта в реальный I/O-адрес.
static uint16_t port_addr(uint16_t uart_id)
{
    int idx = port_index(uart_id);
    if (idx < 0)
        return 0;

    return port_addr_table[idx];
}

// Чтение статусных битов без проверки готовности порта - используется только в self-test
static bool raw_data_available(uint16_t addr)
{
    return (io_read8(addr + UART_REG_LINE_STATUS) & UART_LSR_DATA_READY) != 0;
}

static bool raw_can_write(uint16_t addr)
{
    return (io_read8(addr + UART_REG_LINE_STATUS) & UART_LSR_THR_EMPTY) != 0;
}

/* ===== Приём по прерываниям ===== */
#define RX_RING_SIZE 4096u   // степень двойки
#define RX_DRAIN_PASSES 4096 // предел на случай неисправного UART

typedef struct
{
    uint8_t irq;
    uint8_t vector;
    spinlock_t lock;
    bool routed;
    bool via_ioapic;
} irq_line_t;

static irq_line_t irq_lines[2] = {
    {.irq = 3, .vector = SERIAL_IRQ3, .lock = SPINLOCK_INIT}, // COM2, COM4
    {.irq = 4, .vector = SERIAL_IRQ4, .lock = SPINLOCK_INIT}, // COM1, COM3
};

// Порт -> индекс в irq_lines
static const uint8_t port_line[4] = {1, 0, 1, 0};

// Под локом линии
static struct
{
    volatile bool irq_mode;
    uint32_t head, tail;
    uint8_t data[RX_RING_SIZE];
} rx[4];

// Линия общая, IRQ по фронту: читаем, пока все её порты не опустеют
static void line_drain_locked(uint8_t line)
{
    bool more = true;

    for (int pass = 0; more && pass < RX_DRAIN_PASSES; pass++)
    {
        more = false;
        for (int i = 0; i < 4; i++)
        {
            if (port_line[i] != line || !rx[i].irq_mode)
                continue;

            uint16_t addr = port_addr_table[i];
            if (!raw_data_available(addr))
                continue;

            uint8_t c = io_read8(addr + UART_REG_DATA);
            if (rx[i].head - rx[i].tail < RX_RING_SIZE)
                rx[i].data[rx[i].head++ % RX_RING_SIZE] = c;
            more = true;
        }
    }
}

// out == NULL — только проверить наличие байта
static bool rx_poll(int idx, char *out)
{
    irq_line_t *l = &irq_lines[port_line[idx]];

    unsigned long flags = spin_lock_irqsave(&l->lock);
    line_drain_locked(port_line[idx]); // IRQ мог ещё не дойти
    bool has = rx[idx].head != rx[idx].tail;
    if (has && out)
        *out = (char)rx[idx].data[rx[idx].tail++ % RX_RING_SIZE];
    spin_unlock_irqrestore(&l->lock, flags);
    return has;
}

// Вызывается из isr_serial.asm
void uart16550_irq_handler(uint32_t irq)
{
    uint8_t line = irq == 4;
    irq_line_t *l = &irq_lines[line];

    unsigned long flags = spin_lock_irqsave(&l->lock);
    line_drain_locked(line);
    spin_unlock_irqrestore(&l->lock, flags);

    if (l->via_ioapic)
        lapic_eoi();
    else
        pic_send_eoi(l->irq);
}

static void line_route(irq_line_t *l)
{
    if (l->routed)
        return;

    uint32_t gsi = 0;
    bool low = false, level = false;

    if (ioapic_present() && ioapic_resolve_isa_irq(l->irq, &gsi, &low, &level))
    {
        uint32_t id = lapic_id();
        l->via_ioapic = id <= IOAPIC_MAX_DEST_ID &&
                        ioapic_setup_route(gsi, l->vector, id, low, level);
    }

    if (l->via_ioapic)
    {
        pic_mask_irq(l->irq); // чтобы не пришло и через 8259
        ioapic_unmask(gsi);
    }
    else
    {
        pic_unmask_irq(l->irq);
    }
    l->routed = true;
}

static bool uart_is_ready(uint16_t uart_id);

static const char *uart_irq_enable(uint16_t uart_id)
{
    if (!uart_is_ready(uart_id))
        return NULL;

    int idx = port_index(uart_id);
    uint16_t addr = port_addr(uart_id);
    irq_line_t *l = &irq_lines[port_line[idx]];

    line_route(l);
    rx[idx].irq_mode = true;

    // FIFO без сброса, порог 4 байта
    io_write8(addr + UART_REG_INT_ID_FIFO, 0x41);
    // IER: прерывание по приёму
    io_write8(addr + UART_REG_INT_ENABLE, 0x01);

    return l->via_ioapic ? "ioapic" : "pic";
}

static bool uart_is_ready(uint16_t uart_id)
{
    int idx = port_index(uart_id);
    if (idx < 0)
        return false;

    return ready_flags[idx];
}

// Дополнительно проверяют готовность порта перед чтением статуса
static bool uart_data_available(uint16_t uart_id)
{
    if (!uart_is_ready(uart_id))
        return false;

    int idx = port_index(uart_id);
    if (rx[idx].irq_mode)
        return rx_poll(idx, NULL);

    return raw_data_available(port_addr(uart_id));
}

static bool uart_can_write(uint16_t uart_id)
{
    if (!uart_is_ready(uart_id))
        return false;

    return raw_can_write(port_addr(uart_id));
}

static char uart_read_char(uint16_t uart_id)
{
    // Защита от зависания: порт не готов - возвращаем 0
    if (!uart_is_ready(uart_id))
        return 0;

    int idx = port_index(uart_id);
    if (rx[idx].irq_mode)
    {
        char c;
        while (!rx_poll(idx, &c))
            cpu_relax();
        return c;
    }

    uint16_t addr = port_addr(uart_id);

    while (!raw_data_available(addr))
    {
        cpu_relax();
    }

    return (char)io_read8(addr + UART_REG_DATA);
}

static void uart_write_char(uint16_t uart_id, char c)
{
    // Защита от зависания: порт не готов - байт отбрасывается
    if (!uart_is_ready(uart_id))
        return;

    uint16_t addr = port_addr(uart_id);

    while (!raw_can_write(addr))
    {
        cpu_relax();
    }

    io_write8(addr + UART_REG_DATA, (uint8_t)c);
}

// Самопроверка через loopback-режим UART; вызывается до установки готовности порта
static bool uart_self_test(uint16_t addr)
{
    const uint8_t test_byte = 0xAE;

    // MCR: loopback + OUT2 + OUT1 + RTS
    io_write8(addr + UART_REG_MODEM_CTRL, 0x1E);

    io_write8(addr + UART_REG_DATA, test_byte);

    // Ограничиваем число попыток, чтобы не зависнуть на отсутствующем порту
    for (int i = 0; i < 10000; ++i)
    {
        if (raw_data_available(addr))
        {
            uint8_t got = io_read8(addr + UART_REG_DATA);
            io_write8(addr + UART_REG_MODEM_CTRL, 0x0B); // вернуть нормальный режим
            return got == test_byte;
        }

        cpu_relax();
    }

    io_write8(addr + UART_REG_MODEM_CTRL, 0x0B);
    return false;
}

static bool uart_init(uint16_t uart_id, uint32_t baud_rate)
{
    // Работаем только с известными COM-портами
    int idx = port_index(uart_id);
    if (idx < 0)
        return false;

    uint16_t addr = port_addr_table[idx];

    if (baud_rate == 0)
        baud_rate = 115200;

    // Делитель считаем в 32 битах и подрезаем в диапазон 1..65535
    uint32_t raw_divisor = UART_CLOCK_HZ / baud_rate;
    if (raw_divisor < 1)
        raw_divisor = 1;
    else if (raw_divisor > 0xFFFF)
        raw_divisor = 0xFFFF;
    uint16_t divisor = (uint16_t)raw_divisor;

    // Критическая секция: защищает настройку регистров и ready_flags от race condition
    unsigned long flags = save_flags();
    local_irq_disable();

    // Если порт уже готов - не трогаем железо повторно
    if (ready_flags[idx])
    {
        restore_flags(flags);
        return true;
    }

    // 0. Сбрасываем LCR (и DLAB) в известное состояние
    io_write8(addr + UART_REG_LINE_CTRL, 0x00);

    // 1. Отключаем прерывания UART до uart_irq_enable()
    io_write8(addr + UART_REG_INT_ENABLE, 0x00);

    // 2. Поднимаем DLAB для доступа к регистру делителя
    io_write8(addr + UART_REG_LINE_CTRL, UART_LCR_DLAB);

    // 3. Записываем делитель скорости
    io_write8(addr + UART_REG_DIVISOR_LOW, (uint8_t)(divisor & 0xFF));
    io_write8(addr + UART_REG_DIVISOR_HIGH, (uint8_t)((divisor >> 8) & 0xFF));

    // 4. Опускаем DLAB, формат кадра 8N1
    io_write8(addr + UART_REG_LINE_CTRL, 0x03);

    // 5. Включаем FIFO, очищаем буферы, порог 14 байт
    io_write8(addr + UART_REG_INT_ID_FIFO, 0xC7);

    // 6. Самопроверка через loopback
    bool ok = uart_self_test(addr);

    if (ok)
    {
        // 7. Рабочий режим: поднимаем DTR/RTS/OUT2
        io_write8(addr + UART_REG_MODEM_CTRL, 0x0B);

        // 8. Регистрируем устройство в /dev
        serial_add_device(dev_names[idx], uart_id);
    }

    ready_flags[idx] = ok;

    restore_flags(flags);

    return ok;
}

static const serial_ops_t uart16550_ops = {
    .name = "uart16550",
    .init = uart_init,
    .is_ready = uart_is_ready,
    .data_available = uart_data_available,
    .can_write = uart_can_write,
    .read_char = uart_read_char,
    .write_char = uart_write_char,
    .irq_enable = uart_irq_enable,
};

void uart16550_driver_init(void)
{
    serial_register(&uart16550_ops);
}