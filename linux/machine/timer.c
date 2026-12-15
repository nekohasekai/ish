#include "internal.h"

#include <sys/qos.h>
#include <time.h>

enum : uint64_t {
    TIMER_WAIT_MIN_NS = 1000ULL,
    TIMER_WAIT_MAX_NS = 3600ULL * 1000000000ULL,
};

static void *timer_main(void *arg) {
    struct machine *m = arg;
    struct timer *t = &m->timer;

    pthread_mutex_lock(&t->lock);
    for (;;) {
        while (t->suspended) {
            pthread_cond_wait(&t->cond, &t->lock);
        }
        uint64_t now = emu_counter(m->emu);
        uint64_t earliest = UINT64_MAX;
        for (uint32_t i = 0; i < m->config.cpu_count; i++) {
            uint64_t deadline = t->deadlines[i];
            if (deadline <= now) {
                t->deadlines[i] = UINT64_MAX;
                gic_set_ppi(m, i, GIC_PPI_TIMER, true);
            } else if (deadline < earliest) {
                earliest = deadline;
            }
        }

        if (earliest == UINT64_MAX) {
            pthread_cond_wait(&t->cond, &t->lock);
            continue;
        }
        __uint128_t ns = (__uint128_t)(earliest - now) * 1000000000ULL / emu_counter_frequency();
        if (ns < TIMER_WAIT_MIN_NS) {
            ns = TIMER_WAIT_MIN_NS;
        } else if (ns > TIMER_WAIT_MAX_NS) {
            ns = TIMER_WAIT_MAX_NS;
        }
        struct timespec relative = {
            .tv_sec = (time_t)(ns / 1000000000ULL),
            .tv_nsec = (long)(ns % 1000000000ULL),
        };
        pthread_cond_timedwait_relative_np(&t->cond, &t->lock, &relative);
    }
    return NULL;
}

void timer_init(struct machine *m) {
    struct timer *t = &m->timer;
    pthread_mutex_init(&t->lock, NULL);
    pthread_cond_init(&t->cond, NULL);
    for (uint32_t i = 0; i < MACHINE_MAX_CPUS; i++) {
        t->deadlines[i] = UINT64_MAX;
    }
}

int timer_start(struct machine *m) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_t thread;
    int rc = pthread_create(&thread, &attr, timer_main, m);
    pthread_attr_destroy(&attr);
    return -rc;
}

void timer_set(struct machine *m, uint32_t cpu, uint64_t deadline) {
    struct timer *t = &m->timer;
    pthread_mutex_lock(&t->lock);
    bool asserted = emu_counter(m->emu) >= deadline;
    uint64_t earliest = UINT64_MAX;
    for (uint32_t i = 0; i < m->config.cpu_count; i++) {
        if (t->deadlines[i] < earliest) {
            earliest = t->deadlines[i];
        }
    }
    t->deadlines[cpu] = asserted ? UINT64_MAX : deadline;
    if (!t->suspended && deadline < earliest && !asserted) {
        pthread_cond_signal(&t->cond);
    }
    gic_set_ppi(m, cpu, GIC_PPI_TIMER, asserted);
    pthread_mutex_unlock(&t->lock);
}

void timer_suspend(struct machine *m) {
    struct timer *t = &m->timer;
    pthread_mutex_lock(&t->lock);
    t->suspended = true;
    pthread_cond_signal(&t->cond);
    pthread_mutex_unlock(&t->lock);
}

void timer_resume(struct machine *m) {
    struct timer *t = &m->timer;
    pthread_mutex_lock(&t->lock);
    t->suspended = false;
    pthread_cond_signal(&t->cond);
    pthread_mutex_unlock(&t->lock);
}
