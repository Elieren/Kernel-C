#ifndef SOUND_H
#define SOUND_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "kernel/syscall/syscall.h"

#define SOUND_MAX_DRIVERS 8
#define SOUND_MAX_DEVICES 8
#define SOUND_NAME_MAX 16
#define SOUND_QUEUE_SIZE 64

/* Вызываются под локом устройства, часть из таймера: внутри ждать нельзя */
typedef struct
{
    uint32_t min_frequency;
    uint32_t max_frequency;

    void (*play)(void *ctx, uint32_t frequency); /* до stop() */
    void (*stop)(void *ctx);

    /* PCM s16le; NULL, если не поддерживается. pcm_write() возвращает принятые байты
     * (0 — буфер полон) или -1 при неподдерживаемом формате */
    bool (*pcm_supports)(void *ctx, uint32_t rate, uint32_t channels);
    long (*pcm_write)(void *ctx, uint32_t rate, uint32_t channels, const void *data, size_t bytes);
    uint32_t (*pcm_pending)(void *ctx); /* кадров не сыграно */
    uint32_t (*pcm_underruns)(void *ctx);

    void (*set_volume)(void *ctx, uint32_t percent); /* 0..100 */
    void (*tick)(void *ctx);                         /* раз в миллисекунду */
} sound_ops_t;

typedef struct
{
    const char *name;
    void (*probe)(void); /* на каждое найденное устройство вызывает sound_add_device() */
} sound_driver_t;

void sound_register(const sound_driver_t *drv);

/* Вызывает probe() всех драйверов; true — есть хотя бы одно устройство */
bool sound_init(void);

/* name копируется и должно быть уникальным */
bool sound_add_device(const char *name, const sound_ops_t *ops, void *ctx);

int sound_count(void);
const char *sound_name(int id);   /* NULL, если нет */
int sound_find(const char *name); /* -1, если нет */

/* Возвращает, сколько тонов принято (0 — очередь полна или играет PCM),
 * -1 — недопустимая частота */
long sound_write(int id, const sound_tone_t *tones, size_t count);

#define SOUND_ERR_UNSUPPORTED -1
#define SOUND_ERR_STOPPED -2 /* после sound_pcm_open() вызвали sound_stop() */

/* epoch — метка потока, по ней sound_pcm_write() замечает sound_stop() */
int sound_pcm_open(int id, uint32_t format, uint32_t *epoch);

/* Принятые байты (0 — буфер полон или занят чужим потоком) или SOUND_ERR_* */
long sound_pcm_write(int id, uint32_t format, uint32_t epoch, int owner,
                     const void *data, size_t bytes);

void sound_stop(int id);
bool sound_set_volume(int id, uint32_t percent); /* false — громкости нет */
void sound_get_status(int id, sound_status_t *out);

/* Раз в миллисекунду из таймера */
void sound_tick(void);

/* Без локов: вызывается при остановке системы */
void sound_panic_stop(void);

#endif /* SOUND_H */