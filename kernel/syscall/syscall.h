/* Syscall ABI: номера, константы и структуры. Подключается и ядром, и приложениями
 * (apps/libsys/sys.h), поэтому здесь только <stdint.h> и никаких заголовков ядра.
 * Аргументы передаются в rdi, rsi, rdx, r10, r8, r9. */
#ifndef SYSCALL_H
#define SYSCALL_H

#include <stdint.h>

/* Память */
#define SYSCALL_MALLOC 10
#define SYSCALL_REALLOC 11
#define SYSCALL_FREE 12
#define SYSCALL_KMALLOC_STATS 13
#define SYSCALL_PMM_STATS 14     /* (pmm_stats_t*) -> 0 | SYS_ERR */

/* memory-syscall'ы: 3 аргумента (rdi, rsi, rdx), mmap только анонимный private; brk/mmap — адрес, остальные — 0. */
#define SYSCALL_BRK      15 /* (addr) -> новый brk | SYS_ERR                 */
#define SYSCALL_MMAP     16 /* (addr_hint, len, prot) -> VA | SYS_ERR         */
#define SYSCALL_MUNMAP   17 /* (addr, len) -> 0 | SYS_ERR                    */
#define SYSCALL_MPROTECT 18 /* (addr, len, prot) -> 0 | SYS_ERR              */
#define SYSCALL_MM_INFO  19 /* (mm_info_t*) -> 0 | SYS_ERR */

/* Права mmap/mprotect; W|X запрещён. */
#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4

/* Адресное пространство процесса (SYSCALL_MM_INFO). */
typedef struct
{
    uint64_t vsz;         /* сумма (end-start) всех VMA, байт   */
    uint64_t rss;         /* present user-страницы (штук)      */
    uint64_t brk_start;   /* конец .bss образа                      */
    uint64_t brk_end;     /* текущий brk                            */
    uint64_t mmap_base;   /* «сверху вниз» аллокатор mmap           */
    uint64_t stack_limit; /* предел роста стека                     */
    uint32_t vma_count;   /* сколько VMA занято                     */
    uint32_t vma_limit;   /* максимум VMA                           */
} mm_info_t;

/* Состояние физического аллокатора (SYSCALL_PMM_STATS). */
#define PMM_STATS_ZONES     2  /* zone[0] = DMA32, zone[1] = NORMAL */
#define PMM_STATS_MAX_ORDER 12 /* размер zone[].free_blocks[]: порядки 0..11 */

typedef struct
{
    uint64_t total_pages;    /* все страницы под управлением pmm (usable минус metadata) */
    uint64_t free_pages;
    uint64_t used_pages;     /* total_pages - free_pages */
    uint64_t metadata_bytes; /* массив struct page */
    uint64_t max_phys_addr;  /* 1 + старший физический адрес карты (boot_info) */
    uint64_t alloc_calls;    /* pmm_alloc_pages/pmm_alloc_contig с успехом */
    uint64_t free_calls;     /* принятые pmm_free_pages */
    uint32_t regions;        /* число регионов карты памяти (boot_info.region_count) */
    uint32_t usable_regions; /* из них usable (boot_info.usable_count) */
    struct
    {
        uint64_t total_pages;
        uint64_t free_pages;
        uint32_t free_blocks[PMM_STATS_MAX_ORDER]; /* блоков каждого порядка */
    } zone[PMM_STATS_ZONES];
} pmm_stats_t;

/* Процессы: fork/exec/wait/getpid. */
#define SYSCALL_FORK   20
#define SYSCALL_EXEC   21
#define SYSCALL_WAIT   22
#define SYSCALL_GETPID 23

/* Список процессов и снимок VMA (SYSCALL_PROC_LIST/VMA_LIST). */
#define SYSCALL_PROC_LIST 24
#define SYSCALL_VMA_LIST  25

/* Запись о процессе (SYSCALL_PROC_LIST). */
typedef struct
{
    uint32_t pid;
    char     name[16];  /* '\0'-терминированная копия имени задачи */
    uint64_t vsz;       /* байт  */
    uint64_t rss;       /* байт  */
    uint32_t vma_count; /* штук  */
    uint32_t pad;
} proc_info_t;

/* Запись о VMA (SYSCALL_VMA_LIST). prot: W=0x1, X=0x2, NONE=0x4 (R неявный); flags — отдельное поле (SHARED=0x4).
 * VMA_INFO_NONE=0x4 — расширение ABI: проверять до W/X; размер структуры не менялся. */
typedef struct
{
    uint64_t start;
    uint64_t end;
    uint32_t prot;   /* VMA_INFO_W | VMA_INFO_X | VMA_INFO_NONE (R неявный) */
    uint32_t flags;  /* VMA_INFO_GROWSDOWN | ANON | FILE | MALLOC | ...     */
} vma_info_t;

/* Биты vma_info_t.prot/flags (копия VMA_* из mm/vma.h). */
#define VMA_INFO_W         0x1u  /* запись разрешена (prot)                  */
#define VMA_INFO_X         0x2u  /* исполнение разрешено (prot)              */
#define VMA_INFO_NONE      0x4u  /* PROT_NONE: доступа из ring 3 нет (prot)  */
#define VMA_INFO_SHARED    0x4u  /* файл/shared — пока не используется (flags) */
#define VMA_INFO_GROWSDOWN 0x8u  /* стек: растёт вниз до stack_limit         (flags) */
#define VMA_INFO_ANON      0x10u /* анонимная (demand paging)                (flags) */
#define VMA_INFO_FILE      0x20u /* файл — пока не используется              (flags) */
#define VMA_INFO_MALLOC    0x40u /* блок SYSCALL_MALLOC (10/11/12)           (flags) */
#define VMA_INFO_MALLOC_CONT 0x80u /* не первый кусок разрезанного malloc-блока (flags) */

_Static_assert(VMA_INFO_NONE == 0x4u, "ABI: VMA_INFO_NONE must stay 0x4");
_Static_assert((VMA_INFO_NONE & (VMA_INFO_W | VMA_INFO_X)) == 0,
               "ABI: VMA_INFO_NONE must not overlap prot W/X bits");

/* Определение struct syscall_regs — в asm/syscall_regs.h (только для ядра). */
struct syscall_regs;

/* Питание */
#define SYSCALL_POWER_OFF 100
#define SYSCALL_REBOOT 101

/* Процессы */
#define SYSCALL_TASK_CREATE 200
#define SYSCALL_TASK_LIST 201
#define SYSCALL_TASK_STOP 202
#define SYSCALL_REAP_ZOMBIES 203
#define SYSCALL_TASK_EXIT 204
#define SYSCALL_TASK_IS_ALIVE 205
#define SYSCALL_SET_FOREGROUND 206
#define SYSCALL_WAIT_IRQ 207 /* () уснуть до прерывания */

#define THROW_AN_EXCEPTION 300

/* Графические примитивы */
#define SYSCALL_GFX_DRAW_POINT 400
#define SYSCALL_GFX_DRAW_LINE 401
#define SYSCALL_GFX_DRAW_CIRCLE 402
#define SYSCALL_GFX_FILL_CIRCLE 403
#define SYSCALL_GFX_DRAW_RECT 404
#define SYSCALL_GFX_FILL_RECT 405
#define SYSCALL_GFX_CLEAR 406

/* Текущий каталог */
#define SYSCALL_CHDIR 500  /* (path) */
#define SYSCALL_GETCWD 501 /* (buf, size) -> длина */

/* Файлы: всё остальное, включая консоль и часы. Ошибка — VFS_ERR_* */
#define SYSCALL_OPEN 700    /* (path, flags) -> fd */
#define SYSCALL_CLOSE 701   /* (fd) */
#define SYSCALL_READ 702    /* (fd, buf, size) -> байт */
#define SYSCALL_WRITE 703   /* (fd, buf, size) -> байт */
#define SYSCALL_LSEEK 704   /* (fd, offset, whence) -> позиция */
#define SYSCALL_IOCTL 705   /* (fd, cmd, arg) */
#define SYSCALL_READDIR 706 /* (fd, dirent) -> 1, 0 в конце каталога */
#define SYSCALL_UNLINK 707  /* (path), каталог — только пустой */
#define SYSCALL_MKDIR 708   /* (path) */
#define SYSCALL_STAT 709    /* (path, stat) */
#define SYSCALL_SET_ATTR 710 /* (path, attr, mask) -> 0 | VFS_ERR_* */
#define SYSCALL_GET_ATTR 711 /* (path, uint8_t *attr) -> 0 | VFS_ERR_* */

/* Атрибуты DIR_Attr. */
#ifndef FS_ATTR_READ_ONLY
#define FS_ATTR_READ_ONLY 0x01u
#define FS_ATTR_HIDDEN 0x02u
#define FS_ATTR_SYSTEM 0x04u
#define FS_ATTR_VOLUME_ID 0x08u
#define FS_ATTR_DIRECTORY 0x10u
#define FS_ATTR_ARCHIVE 0x20u
#define FS_ATTR_SETTABLE_MASK (FS_ATTR_READ_ONLY | FS_ATTR_HIDDEN | FS_ATTR_SYSTEM | FS_ATTR_ARCHIVE)
#endif

#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR 0x0002
#define O_ACCMODE 0x0003
#define O_CREAT 0x0100
#define O_TRUNC 0x0200
#define O_APPEND 0x0400
#define O_DIRECTORY 0x0800

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define VFS_OK 0
#define VFS_ERR_BADF -1
#define VFS_ERR_NOENT -2
#define VFS_ERR_EXIST -3
#define VFS_ERR_NOTDIR -4
#define VFS_ERR_ISDIR -5
#define VFS_ERR_NOTEMPTY -6
#define VFS_ERR_INVAL -7
#define VFS_ERR_NOSPC -8
#define VFS_ERR_ACCES -9
#define VFS_ERR_BUSY -10
#define VFS_ERR_IO -11
#define VFS_ERR_NOSYS -12

/* 255 символов UTF-16 -> до 765 байт UTF-8 + NUL. */
#define VFS_NAME_MAX 766
#define VFS_PATH_MAX 1024

#define VFS_TYPE_FILE 0
#define VFS_TYPE_DIR 1
#define VFS_TYPE_CHAR 2

typedef struct
{
    uint32_t size;
    uint8_t type; /* VFS_TYPE_* */
} vfs_stat_t;

typedef struct
{
    char name[VFS_NAME_MAX];
    uint8_t is_dir;
    uint32_t size;
} vfs_dirent_t;

/* ioctl /dev/console; координаты: (x << 16) | y */
#define TIOCSETCOLOR 1  /* цвет 0x00RRGGBB для этого дескриптора */
#define TIOCSETPOS 2    /* позиция следующего write() */
#define TIOCCLEAR 3     /* очистить экран */
#define TIOCBACKSPACE 4 /* стереть arg символов перед курсором, 0 — один */
#define TIOCSETCURSOR 5

/* FAT_IOC_GET_ATTR -> DIR_Attr; FAT_IOC_SET_ATTR: arg = attr | (mask << 8). */
#define FAT_IOC_GET_ATTR 0x46415401u
#define FAT_IOC_SET_ATTR 0x46415402u

/* /dev/console: read() отдаёт размер текстовой сетки терминала (не экрана в пикселях) */
typedef struct
{
    uint32_t cols, rows;
} console_size_t;

/* /dev/keyboard: read() отдаёт накопленные символы, 0 — ввода нет */

/* /dev/serial, serial2..serial4 (COM1..COM4): read() и write() не блокируются,
   write() может записать меньше size; VFS_ERR_BUSY — данных нет или передатчик занят */

/* /dev/mouse: read() отдаёт состояние; pressed/released — события с прошлого read() */
#define MOUSE_LEFT 1
#define MOUSE_RIGHT 2
#define MOUSE_MIDDLE 4

typedef struct
{
    int32_t x, y;     /* позиция в пикселях */
    uint8_t buttons;  /* MOUSE_*: удерживаются сейчас */
    uint8_t pressed;  /* MOUSE_*: нажаты с прошлого read() */
    uint8_t released; /* MOUSE_*: отпущены с прошлого read() */
} mouse_report_t;

/* /dev/rtc: read() отдаёт rtc_time_t, ioctl(RTC_GET_UPTIME) — секунды */
#define RTC_GET_UPTIME 1

typedef struct
{
    uint8_t hh, mm, ss;
    uint8_t day, month;
    uint16_t year;
} rtc_time_t;

#define SOUND_IOC_STOP 1 /* замолчать, очистить очередь, прервать PCM */
#define SOUND_IOC_SET_PCM 2
#define SOUND_IOC_SET_VOLUME 3 /* 0..100, нужен SOUND_CAP_VOLUME */

#define SOUND_PCM_FORMAT(rate, channels) (((uint32_t)(channels) << 24) | (uint32_t)(rate))
#define SOUND_PCM_RATE(format) ((format) & 0x00FFFFFFu)
#define SOUND_PCM_CHANNELS(format) ((format) >> 24)

#define SOUND_IDLE 0
#define SOUND_PLAYING 1

#define SOUND_CAP_PCM 1
#define SOUND_CAP_VOLUME 2

typedef struct
{
    uint32_t frequency;   /* Гц, 0 — пауза */
    uint32_t duration_ms; /* 0 — до следующего тона или SOUND_IOC_STOP */
} sound_tone_t;

typedef struct
{
    uint32_t state;
    uint32_t frequency; /* 0 — тон не звучит */
    uint32_t queued;
    uint32_t free;
    uint32_t min_frequency, max_frequency;
    uint32_t caps;
    uint32_t pcm_pending;   /* кадров не сыграно */
    uint32_t pcm_underruns; /* поток не успел за звуком */
    uint32_t volume;
} sound_status_t;

/* Только для ядра: запустить программу по командной строке; pid или 0, если не удалось */
uint64_t load_and_run_program(const char *cmdline);

#endif // SYSCALL_H