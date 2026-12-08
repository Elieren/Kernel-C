/* Разбор заголовка RIFF/WAVE: обход чанков (LIST и прочие пропускаются),
 * WAVE_FORMAT_EXTENSIBLE, незаполненный размер data у потоковых записей. */
#ifndef PLAY_WAV_H
#define PLAY_WAV_H

#include <stddef.h>
#include <stdint.h>

#define WAV_OK 0
#define WAV_ERR_INVALID -1     /* не RIFF/WAVE или повреждённый заголовок */
#define WAV_ERR_TRUNCATED -2   /* fmt/data не уместились в переданный буфер */
#define WAV_ERR_UNSUPPORTED -3 /* не PCM, не 16 бит или каналов не 1..2 */

#define WAVE_FORMAT_PCM 0x0001
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE

typedef struct
{
    uint32_t rate;
    uint16_t channels;
    uint16_t bits;
    uint32_t data_offset; /* смещение PCM-данных от начала файла */
    uint32_t data_size;   /* байт данных, обрезано по размеру файла, кратно кадру */
} wav_info_t;

static uint16_t wav_rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t wav_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int wav_tag_is(const uint8_t *p, const char *t)
{
    return p[0] == (uint8_t)t[0] && p[1] == (uint8_t)t[1] &&
           p[2] == (uint8_t)t[2] && p[3] == (uint8_t)t[3];
}

/* b/len — начало файла (лучше >= 4096 байт), file_size — полный размер файла */
static int wav_parse(const uint8_t *b, size_t len, uint32_t file_size, wav_info_t *out)
{
    int have_fmt = 0;
    uint16_t format = 0;

    if (len < 12 || !wav_tag_is(b, "RIFF") || !wav_tag_is(b + 8, "WAVE"))
        return WAV_ERR_INVALID;

    /* Чанки: id[4] size[4] данные (с добиванием до чётного) */
    uint64_t pos = 12;
    while (pos + 8 <= len)
    {
        const uint8_t *c = b + pos;
        uint32_t size = wav_rd32(c + 4);
        uint64_t body = pos + 8;

        if (wav_tag_is(c, "fmt "))
        {
            if (size < 16)
                return WAV_ERR_INVALID;
            if (body + 16 > len)
                return WAV_ERR_TRUNCATED;

            format = wav_rd16(b + body);
            out->channels = wav_rd16(b + body + 2);
            out->rate = wav_rd32(b + body + 4);
            out->bits = wav_rd16(b + body + 14);

            if (format == WAVE_FORMAT_EXTENSIBLE)
            {
                /* первые 2 байта SubFormat GUID — настоящий код формата */
                if (size < 40)
                    return WAV_ERR_INVALID;
                if (body + 26 > len)
                    return WAV_ERR_TRUNCATED;
                format = wav_rd16(b + body + 24);
            }
            have_fmt = 1;
        }
        else if (wav_tag_is(c, "data"))
        {
            if (!have_fmt)
                return WAV_ERR_INVALID;
            if (format != WAVE_FORMAT_PCM || out->bits != 16 ||
                out->channels < 1 || out->channels > 2 || out->rate == 0)
                return WAV_ERR_UNSUPPORTED;

            uint32_t avail = file_size > body ? (uint32_t)(file_size - body) : 0;

            /* 0 и 0xFFFFFFFF — заголовок потоковой записи без итогового размера */
            if (size == 0 || size == 0xFFFFFFFFu || size > avail)
                size = avail;
            size -= size % ((uint32_t)out->channels * 2u);

            out->data_offset = (uint32_t)body;
            out->data_size = size;
            return size ? WAV_OK : WAV_ERR_INVALID;
        }

        pos = body + size + (size & 1u);
    }

    return WAV_ERR_TRUNCATED;
}

static const char *wav_strerror(int err)
{
    switch (err)
    {
    case WAV_ERR_TRUNCATED:
        return "WAV header too long or truncated";
    case WAV_ERR_UNSUPPORTED:
        return "unsupported WAV (need PCM 16-bit, mono or stereo)";
    default:
        return "not a valid WAV file";
    }
}

#endif
