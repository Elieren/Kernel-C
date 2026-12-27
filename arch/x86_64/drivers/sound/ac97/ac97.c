/* Intel ICH AC'97. Каждая карта — /dev/sound/ac97_N.
 * Кодек читает PCM из кольца из 32 буферов (BDL) сам: CIV — играющий, LVI — последний
 * разрешённый. Прерывания не используются, sound_tick() опрашивает CIV.
 * DMA-буферы — из зоны DMA32, адреса — через dma_to_phys(). */
#include "ac97.h"
#include "ac97_fpu.h"
#include "drivers/sound/sound.h"
#include "drivers/bus/pci/pci.h"
#include "drivers/serial/serial.h"
#include "lib/graphics/formatting/formatting.h"
#include "lib/string/string.h"
#include "mm/dma/dma.h"
#include <asm/fpu.h>
#include <asm/io.h>
#include <stdarg.h>

#define RING AC97_BDL_ENTRIES
#define CHUNK_FRAMES 4096u
#define CHUNK_BYTES (CHUNK_FRAMES * 4u)
#define RING_BYTES (RING * CHUNK_BYTES)
#define MAXQ (RING - 1u) /* LVI не должен догонять CIV */
#define PREBUF 4u        /* буферов набираем перед стартом */

#define SERVICE_MS 5u
#define IDLE_MS 100u   /* источник молчит: доигрываем остаток */
#define STALL_MS 3000u /* движок запущен, но стоит */
#define DRAIN_MS 50u   /* дать кодеку доиграть FIFO */

#define TONE_MAX_FRAMES 32766u /* предел одного дескриптора */
#define TONE_MIN_FRAMES 2400u
#define TONE_AMPLITUDE 12000
#define MIN_FREQUENCY 20u
#define MAX_FREQUENCY 20000u

enum
{
    AC97_IDLE = 0,
    AC97_TONE,
    AC97_PCM,
};

typedef struct
{
    char name[SOUND_NAME_MAX];
    uint16_t nam;
    uint16_t nabm;
    bool vra;
    uint32_t rate;

    dma_buf_t bdl_dma; /* BDL в DMA32 */
    dma_buf_t ring_dma; /* кольцо PCM в DMA32 */

    ac97_bd_t *bdl;
    uint8_t *ring;

    int mode;
    uint32_t tone_freq;

    /* Буферы нумеруются подряд, буфер n лежит в ring[n % RING]:
     * [head, tail) отданы кодеку, tail заполняется */
    uint32_t head, tail;
    uint32_t fill; /* кадров в буфере tail */
    uint32_t frames[RING];
    uint32_t base; /* номер буфера в дескрипторе 0 */
    bool running;
    uint32_t underruns;

    uint32_t quiet_ms; /* с последнего pcm_write() */
    uint32_t service_ms;
    uint32_t stall_ms;
    uint32_t drain_ms;
    uint32_t last_position; /* CIV и PICB */
} ac97_card_t;

static ac97_card_t g_cards[AC97_MAX_CARDS];

static int16_t g_sin[256];

/* Записи в BDL должны стать видны до записи в порт */
#define dma_barrier() dma_wmb()

static void ac97_log(const char *fmt, ...)
{
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vkformat(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    serial_write_string(1, buf);
}

/* Запись в порт 0x80 занимает ~1 мкс; прерывания здесь запрещены, таймером не обойтись */
static void ac97_udelay(uint32_t us)
{
    for (uint32_t i = 0; i < us; i++)
        io_write8(0x80, 0);
}

static inline uint16_t nam_read(const ac97_card_t *c, uint8_t reg)
{
    return io_read16(c->nam + reg);
}

static inline void nam_write(const ac97_card_t *c, uint8_t reg, uint16_t v)
{
    io_write16(c->nam + reg, v);
}

static inline uintptr_t po(const ac97_card_t *c, uint8_t reg)
{
    return (uintptr_t)c->nabm + AC97_NABM_PO_BASE + reg;
}

static void set_volume(const ac97_card_t *c, uint32_t percent)
{
    /* 5 бит затухания, шаг 1.5 дБ */
    uint16_t att = (uint16_t)(((100u - percent) * 31u + 50u) / 100u);
    uint16_t v = percent ? (uint16_t)((att << 8) | att) : AC97_VOL_MUTE;

    nam_write(c, AC97_NAM_MASTER_VOL, v);
    nam_write(c, AC97_NAM_HP_VOL, v);
    nam_write(c, AC97_NAM_PCM_VOL, 0x0000);
}

/* Не 48 кГц — только с VRA, при остановленном движке */
static bool set_rate(ac97_card_t *c, uint32_t rate)
{
    if (rate == c->rate)
        return true;
    if (!c->vra)
        return false;

    nam_write(c, AC97_NAM_PCM_RATE, (uint16_t)rate);
    ac97_udelay(50);
    if (nam_read(c, AC97_NAM_PCM_RATE) != (uint16_t)rate)
    {
        nam_write(c, AC97_NAM_PCM_RATE, (uint16_t)AC97_SAMPLE_RATE);
        c->rate = AC97_SAMPLE_RATE;
        return false;
    }

    c->rate = rate;
    return true;
}

static bool po_reset(const ac97_card_t *c)
{
    io_write8(po(c, AC97_PO_CR), 0);
    ac97_udelay(100);
    io_write8(po(c, AC97_PO_CR), AC97_CR_RR);
    for (int i = 0; i < 1000; i++)
    {
        if (!(io_read8(po(c, AC97_PO_CR)) & AC97_CR_RR))
            return true;
        ac97_udelay(10);
    }
    return false;
}

static inline void po_stop(const ac97_card_t *c)
{
    io_write8(po(c, AC97_PO_CR), 0);
}

static inline uint32_t po_civ(const ac97_card_t *c)
{
    return io_read8(po(c, AC97_PO_CIV)) & (RING - 1);
}

static inline bool po_halted(const ac97_card_t *c)
{
    return (io_read16(po(c, AC97_PO_SR)) & AC97_SR_DCH) != 0;
}

/* Запуск с дескриптора 0 */
static bool po_start(const ac97_card_t *c, uint32_t lvi)
{
    if (!po_reset(c))
        return false;

    dma_barrier();
    io_write32(po(c, AC97_PO_BDBAR), (uint32_t)dma_to_phys(c->bdl));
    io_write8(po(c, AC97_PO_LVI), (uint8_t)(lvi & (RING - 1)));
    io_write16(po(c, AC97_PO_SR), AC97_SR_LVBCI | AC97_SR_BCIS | AC97_SR_FIFOE);
    io_write8(po(c, AC97_PO_CR), AC97_CR_RPBM);

    /* DCH сбрасывается не сразу */
    for (int i = 0; i < 2000; i++)
    {
        if (!po_halted(c))
            return true;
        ac97_udelay(10);
    }
    return false;
}

static void bd_set(ac97_card_t *c, uint32_t slot, const void *buf, uint32_t frames)
{
    c->bdl[slot].addr = (uint32_t)dma_to_phys(buf);
    c->bdl[slot].samples = (uint16_t)(frames * 2);
    c->bdl[slot].flags = 0;
}

static void reset_playback(ac97_card_t *c)
{
    po_stop(c);
    c->mode = AC97_IDLE;
    c->tone_freq = 0;
    c->running = false;
    c->head = c->tail = c->fill = 0;
    c->drain_ms = 0;
}

static void sin_table_init(void)
{
    kernel_fpu_t fpu;

    kernel_fpu_begin(&fpu);
    ac97_sin_table_fill(g_sin, TONE_AMPLITUDE);
    kernel_fpu_end(&fpu);
}

/* Целое число периодов, чтобы буфер зацикливался без щелчка; возвращает кадры */
static uint32_t tone_build(int16_t *out, uint32_t freq)
{
    uint32_t cycles = (TONE_MIN_FRAMES * freq + AC97_SAMPLE_RATE - 1) / AC97_SAMPLE_RATE;
    uint32_t n = (uint32_t)(((uint64_t)cycles * AC97_SAMPLE_RATE + freq / 2) / freq);

    for (uint32_t i = 0; i < n; i++)
    {
        /* 24.8 */
        uint64_t pos = ((uint64_t)i * cycles * 65536u) / n;
        uint32_t idx = (uint32_t)(pos >> 8) & 255u;
        int32_t frac = (int32_t)(pos & 255u);
        int32_t s0 = g_sin[idx];
        int32_t s1 = g_sin[(idx + 1) & 255u];
        int16_t s = (int16_t)(s0 + ((s1 - s0) * frac) / 256);
        out[2 * i] = s;
        out[2 * i + 1] = s;
    }

    uint32_t reps = TONE_MAX_FRAMES / n;
    for (uint32_t r = 1; r < reps; r++)
        memcpy(&out[(size_t)r * n * 2], out, (size_t)n * 4);

    return n * reps;
}

static void ac97_play(void *ctx, uint32_t freq)
{
    ac97_card_t *c = ctx;

    if (c->mode == AC97_TONE && c->tone_freq == freq)
        return;

    reset_playback(c);
    if (!set_rate(c, AC97_SAMPLE_RATE))
        return;

    uint32_t frames = tone_build((int16_t *)c->ring, freq);
    for (uint32_t i = 0; i < RING; i++)
        bd_set(c, i, c->ring, frames);

    if (!po_start(c, RING - 1))
        return;

    c->mode = AC97_TONE;
    c->tone_freq = freq;
}

/* Все дескрипторы указывают на один буфер: достаточно держать LVI позади CIV */
static void tone_service(ac97_card_t *c)
{
    if (po_halted(c))
    {
        if (!po_start(c, RING - 1))
            reset_playback(c);
        return;
    }
    io_write8(po(c, AC97_PO_LVI), (uint8_t)((po_civ(c) + RING - 1) & (RING - 1)));
}

static inline uint8_t *chunk(const ac97_card_t *c, uint32_t n)
{
    return c->ring + (size_t)(n % RING) * CHUNK_BYTES;
}

static void commit_chunk(ac97_card_t *c)
{
    c->frames[c->tail % RING] = c->fill;

    /* остановленный движок перезапустит pcm_service() */
    if (c->running && !po_halted(c))
    {
        uint32_t slot = (c->tail - c->base) % RING;
        bd_set(c, slot, chunk(c, c->tail), c->fill);
        dma_barrier();
        io_write8(po(c, AC97_PO_LVI), (uint8_t)slot);
    }

    c->tail++;
    c->fill = 0;
}

static void start_stream(ac97_card_t *c)
{
    uint32_t queued = c->tail - c->head;

    c->base = c->head;
    for (uint32_t i = 0; i < queued; i++)
        bd_set(c, i, chunk(c, c->head + i), c->frames[(c->head + i) % RING]);

    if (!po_start(c, queued - 1))
    {
        ac97_log("[%s] cannot start DMA engine\n", c->name);
        reset_playback(c);
        return;
    }
    c->running = true;
    c->stall_ms = 0;
    c->drain_ms = 0;
}

static uint32_t finished_chunks(const ac97_card_t *c, bool halted)
{
    uint32_t queued = c->tail - c->head;
    uint32_t head_slot = (c->head - c->base) % RING;
    uint32_t done = (po_civ(c) - head_slot) & (RING - 1);

    if (halted)
        done++;
    return done > queued ? 0 : done;
}

static void pcm_service(ac97_card_t *c)
{
    bool quiet = c->quiet_ms >= IDLE_MS;

    if (c->running)
    {
        bool halted = po_halted(c);
        c->head += finished_chunks(c, halted);

        if (halted)
        {
            c->running = false;
            if (!quiet)
                c->underruns++;
        }
        else
        {
            uint32_t position = (po_civ(c) << 16) | io_read16(po(c, AC97_PO_PICB));
            c->stall_ms = position == c->last_position ? c->stall_ms + SERVICE_MS : 0;
            c->last_position = position;

            if (c->stall_ms >= STALL_MS)
            {
                ac97_log("[%s] DMA engine stalled, stream dropped\n", c->name);
                reset_playback(c);
                return;
            }
        }
    }

    /* неполный хвост отдаём, когда источник замолчал */
    if (c->fill && quiet && (!c->running || c->tail - c->head <= 1))
        commit_chunk(c);

    uint32_t queued = c->tail - c->head;
    if (!c->running)
    {
        if (queued >= PREBUF || (queued && quiet))
            start_stream(c);
        else if (quiet && !queued && !c->fill)
        {
            /* снять RUN сразу нельзя: обрежется хвост */
            c->drain_ms += SERVICE_MS;
            if (c->drain_ms >= DRAIN_MS)
                reset_playback(c);
        }
    }
}

static bool ac97_pcm_supports(void *ctx, uint32_t rate, uint32_t channels)
{
    const ac97_card_t *c = ctx;

    if (channels < 1 || channels > 2)
        return false;
    if (rate == AC97_SAMPLE_RATE)
        return true;
    return c->vra && rate >= AC97_MIN_RATE && rate < AC97_SAMPLE_RATE;
}

static long ac97_pcm_write(void *ctx, uint32_t rate, uint32_t channels,
                           const void *data, size_t bytes)
{
    ac97_card_t *c = ctx;

    if (c->mode != AC97_PCM)
    {
        reset_playback(c);
        c->underruns = 0;
    }
    if (rate != c->rate)
    {
        reset_playback(c);
        if (!set_rate(c, rate))
            return -1;
    }
    c->mode = AC97_PCM;
    c->quiet_ms = 0;

    const uint8_t *src = data;
    size_t in_frame = channels * sizeof(int16_t);
    size_t done = 0;

    while (bytes - done >= in_frame && c->tail - c->head < MAXQ)
    {
        uint32_t n = CHUNK_FRAMES - c->fill;
        if (n > (bytes - done) / in_frame)
            n = (uint32_t)((bytes - done) / in_frame);

        uint8_t *dst = chunk(c, c->tail) + (size_t)c->fill * 4;
        if (channels == 2)
        {
            memcpy(dst, src + done, (size_t)n * 4);
        }
        else
        {
            for (uint32_t i = 0; i < n; i++)
            {
                memcpy(dst + 4 * i, src + done + 2 * i, 2);
                memcpy(dst + 4 * i + 2, src + done + 2 * i, 2);
            }
        }

        c->fill += n;
        done += (size_t)n * in_frame;
        if (c->fill == CHUNK_FRAMES)
            commit_chunk(c);
    }

    if (!c->running && c->tail - c->head >= PREBUF)
        start_stream(c);

    return (long)done;
}

static uint32_t ac97_pcm_pending(void *ctx)
{
    const ac97_card_t *c = ctx;
    if (c->mode != AC97_PCM)
        return 0;

    bool halted = c->running && po_halted(c);
    uint32_t first = c->head + (c->running ? finished_chunks(c, halted) : 0);
    uint32_t pending = c->fill;

    for (uint32_t n = first; n != c->tail; n++)
        pending += c->frames[n % RING];

    /* вычесть сыгранную часть текущего буфера */
    if (c->running && !halted && first != c->tail)
    {
        uint32_t left = io_read16(po(c, AC97_PO_PICB)) / 2u;
        uint32_t total = c->frames[first % RING];
        if (left <= total)
            pending -= total - left;
    }
    return pending;
}

static uint32_t ac97_pcm_underruns(void *ctx)
{
    return ((const ac97_card_t *)ctx)->underruns;
}

static void ac97_stop(void *ctx)
{
    reset_playback(ctx);
}

static void ac97_set_volume(void *ctx, uint32_t percent)
{
    set_volume(ctx, percent);
}

static void ac97_tick(void *ctx)
{
    ac97_card_t *c = ctx;

    if (c->mode == AC97_IDLE)
        return;
    if (c->quiet_ms < IDLE_MS)
        c->quiet_ms++;
    if (++c->service_ms < SERVICE_MS)
        return;
    c->service_ms = 0;

    if (c->mode == AC97_TONE)
        tone_service(c);
    else
        pcm_service(c);
}

static const sound_ops_t ac97_ops = {
    .min_frequency = MIN_FREQUENCY,
    .max_frequency = MAX_FREQUENCY,
    .play = ac97_play,
    .stop = ac97_stop,
    .pcm_supports = ac97_pcm_supports,
    .pcm_write = ac97_pcm_write,
    .pcm_pending = ac97_pcm_pending,
    .pcm_underruns = ac97_pcm_underruns,
    .set_volume = ac97_set_volume,
    .tick = ac97_tick,
};

/* Раскладка Intel ICH: NAM — BAR0, NABM — BAR1 */
static bool is_ich_ac97(const pci_device_t *d)
{
    return d->class_code == AC97_PCI_CLASS_MULTIMEDIA && d->subclass == AC97_PCI_SUBCLASS_AUDIO &&
           (d->vendor_id == 0x8086 || d->vendor_id == 0x10DE || d->vendor_id == 0x1022) &&
           d->bar_is_io[0] && d->bar_addr[0] && d->bar_is_io[1] && d->bar_addr[1];
}

static bool codec_bringup(ac97_card_t *c)
{
    /* выйти из cold reset */
    io_write32(c->nabm + AC97_NABM_GLOB_CNT, AC97_GLOB_CNT_COLD_RESET_N);

    bool ready = false;
    for (int i = 0; i < 2000 && !ready; i++)
    {
        ready = io_read32(c->nabm + AC97_NABM_GLOB_STA) & AC97_GLOB_STA_PRIMARY_READY;
        if (!ready)
            ac97_udelay(500);
    }
    if (!ready)
    {
        ac97_log("[ac97] primary codec not ready\n");
        return false;
    }

    nam_write(c, AC97_NAM_RESET, 0xFFFF);

    bool powered = false;
    for (int i = 0; i < 2000 && !powered; i++)
    {
        powered = (nam_read(c, AC97_NAM_POWERDOWN) & AC97_POWER_READY_MASK) == AC97_POWER_READY_MASK;
        if (!powered)
            ac97_udelay(500);
    }
    if (!powered)
        ac97_log("[ac97] warning: codec power-up bits not all set (0x%04X)\n",
                 (unsigned)nam_read(c, AC97_NAM_POWERDOWN));

    /* VRA: без него только 48 кГц */
    c->vra = false;
    c->rate = AC97_SAMPLE_RATE;
    if (nam_read(c, AC97_NAM_EXT_ID) & AC97_EXT_VRA)
    {
        nam_write(c, AC97_NAM_EXT_CTRL, (uint16_t)(nam_read(c, AC97_NAM_EXT_CTRL) | AC97_EXT_VRA));
        nam_write(c, AC97_NAM_PCM_RATE, (uint16_t)AC97_SAMPLE_RATE);
        c->vra = (nam_read(c, AC97_NAM_EXT_CTRL) & AC97_EXT_VRA) != 0;
    }

    set_volume(c, 100);
    return po_reset(c);
}

static bool card_init(ac97_card_t *c, const pci_device_t *dev)
{
    memset(c, 0, sizeof(*c));
    c->nam = (uint16_t)dev->bar_addr[0];
    c->nabm = (uint16_t)dev->bar_addr[1];

    /* DMA-память из зоны DMA32 */
    c->bdl_dma = dma_alloc((size_t)PMM_PAGE_SIZE, (size_t)PMM_PAGE_SIZE, 0);
    c->ring_dma = dma_alloc(RING_BYTES, (size_t)PMM_PAGE_SIZE, 0);

    c->bdl = (ac97_bd_t *)c->bdl_dma.virt;
    c->ring = c->ring_dma.virt;

    bool ok = c->bdl && c->ring;
    if (ok)
    {
        /* оба буфера должны быть ниже 4 ГиБ */
        if (!dma_addr_ok_32(c->bdl_dma.phys, c->bdl_dma.size) ||
            !dma_addr_ok_32(c->ring_dma.phys, c->ring_dma.size))
            ok = false;
    }

    if (ok)
    {
        pci_enable_device(dev, true, false, true);
        ok = codec_bringup(c);
    }

    if (!ok)
    {
        dma_free(&c->bdl_dma);
        dma_free(&c->ring_dma);
        c->bdl = NULL;
        c->ring = NULL;
    }
    return ok;
}

static void ac97_probe(void)
{
    unsigned cards = 0;

    sin_table_init();

    for (int i = 0; i < pci_get_device_count() && cards < AC97_MAX_CARDS; i++)
    {
        const pci_device_t *dev = pci_get_device(i);
        if (!is_ich_ac97(dev))
            continue;

        ac97_card_t *c = &g_cards[cards];
        if (!card_init(c, dev))
        {
            ac97_log("[ac97] init failed at %u:%u.%u\n",
                     (unsigned)dev->bus, (unsigned)dev->device, (unsigned)dev->function);
            continue;
        }

        kformat(c->name, sizeof(c->name), "ac97_%u", cards);
        if (!sound_add_device(c->name, &ac97_ops, c))
        {
            dma_free(&c->bdl_dma);
            dma_free(&c->ring_dma);
            c->bdl = NULL;
            c->ring = NULL;
            break;
        }

        ac97_log("[%s] %04X:%04X at %u:%u.%u, VRA=%s\n", c->name,
                 (unsigned)dev->vendor_id, (unsigned)dev->device_id,
                 (unsigned)dev->bus, (unsigned)dev->device, (unsigned)dev->function,
                 c->vra ? "yes" : "no");
        cards++;
    }
}

static const sound_driver_t ac97_driver = {.name = "ac97", .probe = ac97_probe};

void ac97_register(void)
{
    sound_register(&ac97_driver);
}
