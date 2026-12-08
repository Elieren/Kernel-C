#ifndef AC97_H
#define AC97_H

#include <stdint.h>

#define AC97_MAX_CARDS 4

#define AC97_PCI_CLASS_MULTIMEDIA 0x04
#define AC97_PCI_SUBCLASS_AUDIO 0x01

#define AC97_SAMPLE_RATE 48000u
#define AC97_MIN_RATE 8000u

/* NAM (BAR0): регистры кодека */
#define AC97_NAM_RESET 0x00
#define AC97_NAM_MASTER_VOL 0x02
#define AC97_NAM_HP_VOL 0x04
#define AC97_NAM_PCM_VOL 0x18
#define AC97_NAM_POWERDOWN 0x26
#define AC97_NAM_EXT_ID 0x28
#define AC97_NAM_EXT_CTRL 0x2A
#define AC97_NAM_PCM_RATE 0x2C /* нужен VRA */
#define AC97_POWER_READY_MASK 0x000F
#define AC97_EXT_VRA 0x0001
#define AC97_VOL_MUTE 0x8000

/* NABM (BAR1): DMA-движок; PO — канал PCM Out */
#define AC97_NABM_PO_BASE 0x10
#define AC97_PO_BDBAR 0x00 /* физ. адрес BDL */
#define AC97_PO_CIV 0x04   /* текущий дескриптор */
#define AC97_PO_LVI 0x05   /* последний валидный дескриптор */
#define AC97_PO_SR 0x06
#define AC97_PO_PICB 0x08 /* сэмплов осталось в текущем буфере */
#define AC97_PO_CR 0x0B

#define AC97_NABM_GLOB_CNT 0x2C
#define AC97_NABM_GLOB_STA 0x30

#define AC97_CR_RPBM 0x01 /* запуск DMA */
#define AC97_CR_RR 0x02   /* сброс регистров канала */

#define AC97_SR_DCH 0x0001 /* DMA остановлен */
#define AC97_SR_LVBCI 0x0004
#define AC97_SR_BCIS 0x0008
#define AC97_SR_FIFOE 0x0010

#define AC97_GLOB_CNT_COLD_RESET_N 0x00000002u
#define AC97_GLOB_STA_PRIMARY_READY 0x00000100u

/* Buffer Descriptor List */
#define AC97_BDL_ENTRIES 32

typedef struct __attribute__((packed))
{
    uint32_t addr;
    uint16_t samples; /* L и R считаются отдельно */
    uint16_t flags;
} ac97_bd_t;

void ac97_register(void);

#endif /* AC97_H */
