#include "worker.h"

static int SDLCALL work(void *opaque) {
    SoftwareWorker *w = opaque;
    for (;;) {
        SDL_SemWait(w->start);
        if (w->stop)
            return 0;
        w->run(w->context);
        SDL_SemPost(w->done);
    }
}

bool software_worker_create(SoftwareWorker *w, const char *name, void (*run)(void *), void *context) {
    w->context = context;
    w->run = run;
    w->start = SDL_CreateSemaphore(0);
    w->done = SDL_CreateSemaphore(0);
    if (w->start && w->done)
        w->thread = SDL_CreateThread(work, name, w);
    return w->thread != NULL;
}

void software_worker_submit(SoftwareWorker *w) {
    w->busy = true;
    SDL_SemPost(w->start);
}

bool software_worker_ready(SoftwareWorker *w, bool wait) {
    if (w->busy && (wait ? SDL_SemWait(w->done) : SDL_SemTryWait(w->done)) == 0)
        w->busy = false;
    return !w->busy;
}

void software_worker_destroy(SoftwareWorker *w) {
    if (w->thread) {
        software_worker_ready(w, true);
        w->stop = true;
        SDL_SemPost(w->start);
        SDL_WaitThread(w->thread, NULL);
    }
    if (w->start)
        SDL_DestroySemaphore(w->start);
    if (w->done)
        SDL_DestroySemaphore(w->done);
    *w = (SoftwareWorker){0};
}

static void draw_rows(void *opaque) {
    SoftwareRasterJob *job = opaque;
    job->draw_rows(job->draw, job->first, job->end);
}

void software_raster_workers_create(SoftwareRasterWorkers *workers) {
    int cpus = SDL_GetCPUCount();
    for (unsigned i = 1; i < SOFTWARE_RASTER_THREADS && (int)i < cpus; i++) {
        SoftwareWorker *worker = &workers->jobs[i - 1].worker;
        if (!software_worker_create(worker, "Software RDP raster", draw_rows, &workers->jobs[i - 1])) {
            software_worker_destroy(worker);
            break;
        }
        workers->count++;
    }
}

void software_raster_workers_draw(SoftwareRasterWorkers *workers, SoftwareRasterRows draw_rows, void *draw,
                                  const unsigned *rows, unsigned bands) {
    unsigned helpers = bands - 1;
    for (unsigned i = 0; i < helpers; i++) {
        SoftwareRasterJob *job = &workers->jobs[i];
        job->draw_rows = draw_rows;
        job->draw = draw;
        job->first = rows[i];
        job->end = rows[i + 1];
        software_worker_submit(&job->worker);
    }
    draw_rows(draw, rows[helpers], rows[bands]);
    for (unsigned i = 0; i < helpers; i++)
        software_worker_ready(&workers->jobs[i].worker, true);
}

void software_raster_workers_destroy(SoftwareRasterWorkers *workers) {
    for (unsigned i = 0; i < workers->count; i++)
        software_worker_destroy(&workers->jobs[i].worker);
    workers->count = 0;
}
