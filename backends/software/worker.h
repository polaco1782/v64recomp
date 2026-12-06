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

enum { SOFTWARE_RASTER_THREADS = 4 };

typedef void (*SoftwareRasterRows)(void *draw, unsigned first, unsigned end);

typedef struct {
    SoftwareWorker worker;
    SoftwareRasterRows draw_rows;
    void *draw;
    unsigned first, end;
} SoftwareRasterJob;

typedef struct SoftwareRasterWorkers {
    SoftwareRasterJob jobs[SOFTWARE_RASTER_THREADS - 1];
    unsigned count;
} SoftwareRasterWorkers;

void software_raster_workers_create(SoftwareRasterWorkers *);
void software_raster_workers_draw(SoftwareRasterWorkers *, SoftwareRasterRows, void *draw, const unsigned *rows,
                                  unsigned bands);
void software_raster_workers_destroy(SoftwareRasterWorkers *);
#endif
