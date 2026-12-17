#include "serial.h"
#include "lib/string/string.h"
#include <stddef.h>

static const serial_ops_t *active = NULL;

typedef struct
{
    char name[SERIAL_NAME_MAX];
    uint16_t port;
} serial_device_t;

/* Заполняется до планировщика, лок не нужен */
static serial_device_t g_devices[SERIAL_MAX_DEVICES];
static int g_device_count = 0;

void serial_register(const serial_ops_t *ops)
{
    active = ops;
}

bool serial_add_device(const char *name, uint16_t port)
{
    if (!name || !name[0] || strlen(name) >= SERIAL_NAME_MAX || !port ||
        g_device_count >= SERIAL_MAX_DEVICES)
        return false;

    for (int i = 0; i < g_device_count; i++)
        if (g_devices[i].port == port || !strcmp(g_devices[i].name, name))
            return false;

    strncpy(g_devices[g_device_count].name, name, SERIAL_NAME_MAX - 1);
    g_devices[g_device_count].port = port;
    g_device_count++;
    return true;
}

int serial_count(void)
{
    return g_device_count;
}

const char *serial_name(int id)
{
    return (id >= 0 && id < g_device_count) ? g_devices[id].name : NULL;
}

int serial_find(const char *name)
{
    for (int i = 0; i < g_device_count; i++)
        if (!strcmp(g_devices[i].name, name))
            return i;
    return -1;
}

uint16_t serial_port(int id)
{
    return (id >= 0 && id < g_device_count) ? g_devices[id].port : 0;
}

bool serial_init(uint16_t port, uint32_t baud_rate)
{
    if (!active || !active->init)
        return false;

    return active->init(port, baud_rate);
}

const char *serial_irq_enable(uint16_t port)
{
    if (!active || !active->irq_enable)
        return NULL;

    return active->irq_enable(port);
}

bool serial_is_ready(uint16_t port)
{
    if (!active || !active->is_ready)
        return false;

    return active->is_ready(port);
}

bool serial_data_available(uint16_t port)
{
    if (!active || !active->data_available)
        return false;

    return active->data_available(port);
}

bool serial_can_write(uint16_t port)
{
    if (!active || !active->can_write)
        return false;

    return active->can_write(port);
}

char serial_read_char(uint16_t port)
{
    if (!active || !active->read_char)
        return 0;

    return active->read_char(port);
}

bool serial_try_read_char(uint16_t port, char *out)
{
    // Защита от NULL
    if (!out)
        return false;

    if (!serial_data_available(port))
        return false;

    *out = serial_read_char(port);
    return true;
}

void serial_write_char(uint16_t port, char c)
{
    if (!active || !active->write_char)
        return;

    active->write_char(port, c);
}

void serial_write_string(uint16_t port, const char *str)
{
    if (!str)
        return;

    while (*str)
    {
        if (*str == '\n')
            serial_write_char(port, '\r');

        serial_write_char(port, *str);
        str++;
    }
}