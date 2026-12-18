/* fsd: поток ядра, единственный владелец состояния ФС и диска.
 * Задачи кладут запрос в lock-free очередь и спят, fsd выполняет их по одному. */
#ifndef FSD_H
#define FSD_H

typedef long (*fs_call_fn)(void *arg);

/* До вызова fs_call() выполняет fn на месте (загрузка, прерывания запрещены) */
void fsd_start(void);

/* Выполнить fn(arg) в fsd и вернуть результат. Вызывающий спит: не звать под
 * спинлоком или BKL. arg должен жить до возврата. */
long fs_call(fs_call_fn fn, void *arg);

/* 1 - текущему коду можно трогать состояние ФС напрямую */
int fsd_owns_fs(void);

/* pid задачи, по чьему запросу работает ФС */
int fsd_caller_pid(void);

/* Выполнить fn(arg) последней операцией ФС и больше запросов не принимать */
long fsd_quiesce(fs_call_fn fn, void *arg);
int fsd_quiesced(void);

/* Только для panic(): fn(arg) на месте; если fsd занят слишком долго - busy */
long fsd_call_panic(fs_call_fn fn, void *arg, long busy);

#endif
