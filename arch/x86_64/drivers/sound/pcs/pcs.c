#include "pcs.h"
#include "drivers/sound/sound.h"
#include <asm/io.h>
#include "lib/graphics/formatting/formatting.h"

#define PC_SPEAKER_PORT 0x61
#define PIT_CHANNEL2_PORT 0x42
#define PIT_COMMAND_PORT 0x43
#define PIT_ACCESS_LOHI 0xB6
#define SPEAKER_GATE_MASK 0x01
#define SPEAKER_DATA_MASK 0x02

static void enable_speaker(void)
{
    uint8_t state = io_read8(PC_SPEAKER_PORT);
    state |= (SPEAKER_GATE_MASK | SPEAKER_DATA_MASK);
    io_write8(PC_SPEAKER_PORT, state);
}

static void disable_speaker(void)
{
    uint8_t state = io_read8(PC_SPEAKER_PORT);
    state &= ~(SPEAKER_GATE_MASK | SPEAKER_DATA_MASK);
    io_write8(PC_SPEAKER_PORT, state);
}

static void set_pit_frequency(uint32_t frequency)
{
    uint32_t divisor = PIT_FREQUENCY / frequency;

    if (divisor < 2)
        divisor = 2;
    if (divisor > 65535)
        divisor = 65535;

    io_write8(PIT_COMMAND_PORT, PIT_ACCESS_LOHI);
    io_write8(PIT_CHANNEL2_PORT, (uint8_t)(divisor & 0xFF));
    io_write8(PIT_CHANNEL2_PORT, (uint8_t)((divisor >> 8) & 0xFF));
}

static bool pcs_detect(void)
{
    uint8_t orig = io_read8(PC_SPEAKER_PORT);
    io_write8(PC_SPEAKER_PORT, orig | SPEAKER_GATE_MASK | SPEAKER_DATA_MASK);
    uint8_t test = io_read8(PC_SPEAKER_PORT);
    io_write8(PC_SPEAKER_PORT, orig);
    return (test & (SPEAKER_GATE_MASK | SPEAKER_DATA_MASK)) ==
           (SPEAKER_GATE_MASK | SPEAKER_DATA_MASK);
}

static void pcs_play(void *ctx, uint32_t frequency)
{
    (void)ctx;
    set_pit_frequency(frequency);
    enable_speaker();
}

static void pcs_stop(void *ctx)
{
    (void)ctx;
    disable_speaker();
}

static const sound_ops_t pcs_ops = {
    .min_frequency = MIN_FREQUENCY,
    .max_frequency = MAX_FREQUENCY,
    .play = pcs_play,
    .stop = pcs_stop,
};

/* PC speaker на машине один, поэтому имя без номера */
static void pcs_probe(void)
{
    disable_speaker();

    if (!pcs_detect())
    {
        kprint(KPRINT_LOG, "PCS: PCS not found");
        return;
    }
    sound_add_device("pcs", &pcs_ops, NULL);
}

static const sound_driver_t pcs_driver = {.name = "pcs", .probe = pcs_probe};

void pcs_register(void)
{
    sound_register(&pcs_driver);
}
