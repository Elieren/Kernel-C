#include "tasks.h"
#include "kernel/sched/multitask/multitask.h"
#include "kernel/syscall/syscall.h"
#include "fs/vfs/vfs.h"
#include "mm/malloc/malloc.h"
#include "lib/string/string.h"
#include "drivers/video/video.h"
#include <asm/cpu.h>
#include "lib/sync/spinlock/spinlock.h"

extern bool screen_refresh_status;
extern bool graphics_mode;

/* Задача-реапер: бесконечно вызывает reap_zombies() */
void zombie_reaper_task(void)
{
    for (;;)
    {
        reap_zombies();
        halt();
    }
}

void screen_refresh(void)
{
    for (;;)
    {
        if (screen_refresh_status)
        {
            /* framebuffer общий с syscall-путём, который рисует под BKL */
            unsigned long fl = bkl_lock_irqsave();
            video_update_screen();
            screen_refresh_status = false;
            bkl_unlock_irqrestore(fl);
        }
        halt();
    }
}

/* Запустить программы из /boot_d/autorun.rc (абсолютные пути через ';') */
static void run_autorun(void)
{
    char *list = vfs_load("/boot_d/autorun.rc", NULL);
    if (!list)
        return;

    char *save = NULL;
    for (char *path = strtok_r(list, ";\r\n", &save); path; path = strtok_r(NULL, ";\r\n", &save))
    {
        while (*path == ' ' || *path == '\t')
            path++;
        if (*path == '/')
            load_and_run_program(path);
    }
    free(list);
}

/* Регистрация всех стартовых задач */
void tasks_init(void)
{
    run_autorun();

    task_create(zombie_reaper_task, 0, "ZombieReap");
    if (graphics_mode)
        task_create(screen_refresh, 0, "ScreenRefresh");
}