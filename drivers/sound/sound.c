#include "sound.h"
#include "lib/string/string.h"
#include "lib/sync/spinlock/spinlock.h"

typedef struct
{
    char name[SOUND_NAME_MAX];
    const sound_ops_t *ops;
    void *ctx;

    /* Всё ниже и вызовы ops — под lock: его берут syscall'ы с любого ядра и тик таймера */
    spinlock_t lock;

    sound_tone_t queue[SOUND_QUEUE_SIZE];
    uint32_t head;
    uint32_t count;
    uint32_t frequency;    /* какой тон звучит сейчас, 0 — тишина */
    uint32_t remaining_ms; /* 0 — тон или пауза без срока */
    bool busy;             /* идёт тон или пауза из очереди */

    int pcm_owner;       /* чей поток сейчас в буфере */
    uint32_t pcm_format; /* и в каком формате */
    uint32_t epoch;      /* растёт на каждом sound_stop() */
    uint32_t volume;
} sound_device_t;

/* ---- Реестр драйверов и устройств --------------------------- */

static const sound_driver_t *g_drivers[SOUND_MAX_DRIVERS];
static int g_driver_count = 0;

static sound_device_t g_devices[SOUND_MAX_DEVICES];
static int g_device_count = 0;

void sound_register(const sound_driver_t *drv)
{
    if (!drv || !drv->probe || g_driver_count >= SOUND_MAX_DRIVERS)
        return;
    g_drivers[g_driver_count++] = drv;
}

bool sound_init(void)
{
    for (int i = 0; i < g_driver_count; i++)
        g_drivers[i]->probe();
    return g_device_count > 0;
}

bool sound_add_device(const char *name, const sound_ops_t *ops, void *ctx)
{
    if (!name || !name[0] || strlen(name) >= SOUND_NAME_MAX || !ops || !ops->play || !ops->stop ||
        g_device_count >= SOUND_MAX_DEVICES || sound_find(name) >= 0)
        return false;

    sound_device_t *dev = &g_devices[g_device_count];
    strncpy(dev->name, name, SOUND_NAME_MAX - 1);
    dev->ops = ops;
    dev->ctx = ctx;
    dev->volume = 100;
    g_device_count++;
    return true;
}

static sound_device_t *get_device(int id)
{
    return (id >= 0 && id < g_device_count) ? &g_devices[id] : NULL;
}

int sound_count(void)
{
    return g_device_count;
}

const char *sound_name(int id)
{
    sound_device_t *dev = get_device(id);
    return dev ? dev->name : NULL;
}

int sound_find(const char *name)
{
    for (int i = 0; i < g_device_count; i++)
        if (!strcmp(g_devices[i].name, name))
            return i;
    return -1;
}

static uint32_t pcm_pending(sound_device_t *dev)
{
    return dev->ops->pcm_pending ? dev->ops->pcm_pending(dev->ctx) : 0;
}

/* ---- Очередь тонов ------------------------------------------ */

/* Взять следующий тон из очереди или замолчать. Вызывать под dev->lock. */
static void start_next(sound_device_t *dev)
{
    sound_tone_t tone = {0, 0};

    if (dev->count)
    {
        tone = dev->queue[dev->head];
        dev->head = (dev->head + 1) % SOUND_QUEUE_SIZE;
        dev->count--;
    }

    if (tone.frequency)
        dev->ops->play(dev->ctx, tone.frequency);
    else
        dev->ops->stop(dev->ctx);

    dev->frequency = tone.frequency;
    dev->remaining_ms = tone.duration_ms;
    dev->busy = tone.frequency || tone.duration_ms;
}

long sound_write(int id, const sound_tone_t *tones, size_t count)
{
    sound_device_t *dev = get_device(id);
    if (!dev)
        return -1;

    unsigned long flags = spin_lock_irqsave(&dev->lock);

    size_t space = SOUND_QUEUE_SIZE - dev->count;
    size_t n = count < space ? count : space;

    /* Сначала проверяем всё принимаемое, потом кладём */
    for (size_t i = 0; i < n; i++)
    {
        sound_tone_t tone;
        memcpy(&tone, &tones[i], sizeof(tone));
        if (tone.frequency && (tone.frequency < dev->ops->min_frequency ||
                               tone.frequency > dev->ops->max_frequency))
        {
            spin_unlock_irqrestore(&dev->lock, flags);
            return -1;
        }
    }

    if (pcm_pending(dev)) /* тон не перебивает недоигранный PCM */
        n = 0;

    for (size_t i = 0; i < n; i++)
    {
        uint32_t tail = (dev->head + dev->count) % SOUND_QUEUE_SIZE;
        memcpy(&dev->queue[tail], &tones[i], sizeof(dev->queue[tail]));
        dev->count++;
    }

    /* Свободное устройство начинает сразу, занятое переключит sound_tick() */
    if (!dev->busy && dev->count)
        start_next(dev);

    spin_unlock_irqrestore(&dev->lock, flags);
    return (long)n;
}

/* ---- PCM ----------------------------------------------------- */

static bool pcm_supported(sound_device_t *dev, uint32_t format)
{
    return dev->ops->pcm_write &&
           dev->ops->pcm_supports(dev->ctx, SOUND_PCM_RATE(format), SOUND_PCM_CHANNELS(format));
}

int sound_pcm_open(int id, uint32_t format, uint32_t *epoch)
{
    sound_device_t *dev = get_device(id);
    if (!dev)
        return SOUND_ERR_UNSUPPORTED;

    unsigned long flags = spin_lock_irqsave(&dev->lock);
    int rc = pcm_supported(dev, format) ? 0 : SOUND_ERR_UNSUPPORTED;
    *epoch = dev->epoch;
    spin_unlock_irqrestore(&dev->lock, flags);
    return rc;
}

long sound_pcm_write(int id, uint32_t format, uint32_t epoch, int owner,
                     const void *data, size_t bytes)
{
    sound_device_t *dev = get_device(id);
    if (!dev)
        return SOUND_ERR_UNSUPPORTED;

    unsigned long flags = spin_lock_irqsave(&dev->lock);
    long n = 0;

    if (!pcm_supported(dev, format))
    {
        n = SOUND_ERR_UNSUPPORTED;
    }
    else if (epoch != dev->epoch)
    {
        n = SOUND_ERR_STOPPED;
    }
    else if (!pcm_pending(dev) || (dev->pcm_owner == owner && dev->pcm_format == format))
    {
        /* PCM перебивает тоны */
        if (dev->busy || dev->count)
        {
            dev->count = 0;
            start_next(dev);
        }

        n = dev->ops->pcm_write(dev->ctx, SOUND_PCM_RATE(format), SOUND_PCM_CHANNELS(format),
                                data, bytes);
        if (n < 0)
            n = SOUND_ERR_UNSUPPORTED;
        else if (n > 0)
        {
            dev->pcm_owner = owner;
            dev->pcm_format = format;
        }
    }

    spin_unlock_irqrestore(&dev->lock, flags);
    return n;
}

/* ---- Управление и состояние ---------------------------------- */

void sound_stop(int id)
{
    sound_device_t *dev = get_device(id);
    if (!dev)
        return;

    unsigned long flags = spin_lock_irqsave(&dev->lock);
    dev->epoch++;
    dev->count = 0;
    start_next(dev); /* очередь пуста: выключает звук */
    spin_unlock_irqrestore(&dev->lock, flags);
}

bool sound_set_volume(int id, uint32_t percent)
{
    sound_device_t *dev = get_device(id);
    if (!dev || !dev->ops->set_volume || percent > 100)
        return false;

    unsigned long flags = spin_lock_irqsave(&dev->lock);
    dev->volume = percent;
    dev->ops->set_volume(dev->ctx, percent);
    spin_unlock_irqrestore(&dev->lock, flags);
    return true;
}

void sound_get_status(int id, sound_status_t *out)
{
    memset(out, 0, sizeof(*out));

    sound_device_t *dev = get_device(id);
    if (!dev)
        return;

    unsigned long flags = spin_lock_irqsave(&dev->lock);
    out->pcm_pending = pcm_pending(dev);
    out->state = (dev->busy || out->pcm_pending) ? SOUND_PLAYING : SOUND_IDLE;
    out->frequency = dev->frequency;
    out->queued = dev->count;
    out->free = SOUND_QUEUE_SIZE - dev->count;
    out->min_frequency = dev->ops->min_frequency;
    out->max_frequency = dev->ops->max_frequency;
    out->caps = (dev->ops->pcm_write ? SOUND_CAP_PCM : 0) |
                (dev->ops->set_volume ? SOUND_CAP_VOLUME : 0);
    out->pcm_underruns = dev->ops->pcm_underruns ? dev->ops->pcm_underruns(dev->ctx) : 0;
    out->volume = dev->volume;
    spin_unlock_irqrestore(&dev->lock, flags);
}

void sound_tick(void)
{
    for (int i = 0; i < g_device_count; i++)
    {
        sound_device_t *dev = &g_devices[i];

        unsigned long flags = spin_lock_irqsave(&dev->lock);
        if (dev->busy && dev->remaining_ms)
        {
            if (--dev->remaining_ms == 0)
                start_next(dev);
        }
        else if (dev->count) /* тон без срока уступает следующему */
        {
            start_next(dev);
        }

        if (dev->ops->tick)
            dev->ops->tick(dev->ctx);
        spin_unlock_irqrestore(&dev->lock, flags);
    }
}

void sound_panic_stop(void)
{
    for (int i = 0; i < g_device_count; i++)
    {
        sound_device_t *dev = &g_devices[i];
        dev->count = 0; /* чтобы тик не запустил следующий тон */
        dev->busy = false;
        dev->ops->stop(dev->ctx);
    }
}
