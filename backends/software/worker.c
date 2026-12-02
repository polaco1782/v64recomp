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
