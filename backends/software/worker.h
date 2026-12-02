#ifndef RECOMP_SOFTWARE_WORKER_H
#define RECOMP_SOFTWARE_WORKER_H
#include <SDL.h>
#include <stdbool.h>

/* One outstanding job per worker. Only the owner submits, polls and joins.
 * The semaphore handoffs transfer exclusive access to the job's buffers. */
typedef struct {
    SDL_Thread *thread;
    SDL_sem *start, *done;
    void (*run)(void *);
    void *context;
    bool busy, stop;
} SoftwareWorker;

bool software_worker_create(SoftwareWorker *worker, const char *name, void (*run)(void *), void *context);
void software_worker_submit(SoftwareWorker *worker);
bool software_worker_ready(SoftwareWorker *worker, bool wait);
void software_worker_destroy(SoftwareWorker *worker);
#endif
