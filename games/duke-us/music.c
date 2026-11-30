#include "music.h"
#include "duke_input_config.h"
#include "duke_music_config.h"
#include "host.h"
#include <SDL2/SDL.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_STDIO
#include "minimp3_ex.h"

#define ALBUM_URL "https://downloads.khinsider.com/game-soundtracks/album/duke-nukem-3d/"
#define ALBUM_MEDIA_PATH "/soundtracks/duke-nukem-3d/"
#define MAX_MP3_BYTES (24u * 1024 * 1024)

/* Indexed by the loaded N64 map ID, in the cartridge's level title order. */
static const uint8_t level_tracks[] = {
    2,  3,  4,  5,  7,  6,  6,  35, /* Hollywood Holocaust through Duke-Burger */
    9,  10, 11, 12, 13, 14, 15, 16, /* Spaceport through Dark Side */
    17, 17, 19, 20, 21, 22, 23, 24, /* Dreadnought through Movie Set */
    25, 26, 27, 28, 42, 30,         /* Rabid Transit through Freeway */
    29, 36, 18, 6,                  /* Castle Dukenstein, Piracy, Shaft, Noctis Labyrinthus */
};

static const char *const track_titles[43] = {
    [2] = "Stalker",
    [3] = "Taking the Death Toll",
    [4] = "The City Streets",
    [5] = "Water World",
    [6] = "Sneaky Snake",
    [7] = "The Call of Death",
    [9] = "Future Military Conquests",
    [10] = "Space Storm",
    [11] = "Gut Wrencher",
    [12] = "Robocreeping",
    [13] = "Stalag 3-D",
    [14] = "Pissed!",
    [15] = "Aliens, Say Your Prayers!",
    [16] = "Plasma",
    [17] = "Alfred H. (My Family"
           "\xe2\x80\x99"
           "s Plot)",
    [18] = "Gloomy",
    [19] = "In Tents",
    [20] = "In Hiding",
    [21] = "Going After the Fat Commander",
    [22] = "Taking Names",
    [23] = "Subway",
    [24] = "Invader",
    [25] = "Gotham",
    [26] = "233.778 Celsius",
    [27] = "Lord of L.A.",
    [28] = "Urban Jungle",
    [29] = "Spook",
    [30] = "Whomp",
    [35] = "Preparation D",
    [36] = "Calypso Facto",
    [42] = "Restricted Area",
};

typedef struct Download {
    uint8_t *data;
    size_t size, capacity, limit;
} Download;

typedef struct MusicTrack {
    mp3dec_ex_t decoder;
    uint8_t *data;
} MusicTrack;

struct DukeMusic {
    char cache_dir[4096];
    SDL_Thread *worker;
    SDL_atomic_t canceled, finished;
    unsigned selected, worker_track;
    bool attempted;
    MusicTrack *result, *current;
    SDL_AudioStream *stream;
};

static void close_track(MusicTrack *track) {
    if (track) {
        mp3dec_ex_close(&track->decoder);
        free(track->data);
        free(track);
    }
}

static MusicTrack *open_track(uint8_t *data, size_t size) {
    MusicTrack *track = calloc(1, sizeof(*track));
    if (!track) {
        free(data);
        return NULL;
    }
    track->data = data;
    mp3dec_ex_t *decoder = &track->decoder;
    mp3d_sample_t probe[MINIMP3_MAX_SAMPLES_PER_FRAME];
    if (mp3dec_ex_open_buf(decoder, data, size, MP3D_SEEK_TO_SAMPLE) || decoder->info.layer != 3 ||
        (decoder->info.channels != 1 && decoder->info.channels != 2) || decoder->info.hz <= 0 ||
        !mp3dec_ex_read(decoder, probe, SDL_arraysize(probe)) || mp3dec_ex_seek(decoder, 0)) {
        close_track(track);
        return NULL;
    }
    return track;
}

static MusicTrack *read_cache(const char *path) {
    SDL_RWops *file = SDL_RWFromFile(path, "rb");
    if (!file)
        return NULL;
    Sint64 size = SDL_RWsize(file);
    uint8_t *data = size > 0 && size <= MAX_MP3_BYTES ? malloc((size_t)size) : NULL;
    bool complete = data && SDL_RWread(file, data, 1, (size_t)size) == (size_t)size;
    SDL_RWclose(file);
    if (complete)
        return open_track(data, (size_t)size);
    free(data);
    return NULL;
}

static bool write_cache(const char *directory, const char *path, const uint8_t *data, size_t size) {
    if (!recomp_create_directories(directory))
        return false;
    char temporary[4096];
    int length = snprintf(temporary, sizeof(temporary), "%s.%d.%llu.part", path, getpid(),
                          (unsigned long long)recomp_monotonic_ns());
    if (length < 0 || (size_t)length >= sizeof(temporary))
        return false;
#ifdef _WIN32
    wchar_t *native_temp = recomp_wide_path(temporary);
    wchar_t *native_path = recomp_wide_path(path);
    FILE *file = native_temp && native_path ? _wfopen(native_temp, L"wbx") : NULL;
#else
    FILE *file = fopen(temporary, "wbx");
#endif
    bool ok = false;
    if (file) {
        bool written = fwrite(data, 1, size, file) == size;
        bool closed = !fclose(file);
#ifdef _WIN32
        ok = written && closed && MoveFileExW(native_temp, native_path, MOVEFILE_REPLACE_EXISTING);
        if (!ok)
            DeleteFileW(native_temp);
#else
        ok = written && closed && !rename(temporary, path);
        if (!ok)
            remove(temporary);
#endif
    }
#ifdef _WIN32
    free(native_temp);
    free(native_path);
#endif
    return ok;
}

static size_t receive_download(char *data, size_t size, size_t count, void *opaque) {
    Download *download = opaque;
    if (size && count > (download->limit - download->size) / size)
        return 0;
    size_t bytes = size * count;
    size_t needed = download->size + bytes + 1;
    if (needed > download->capacity) {
        size_t capacity = download->capacity ? download->capacity * 2 : 4096;
        if (capacity < needed)
            capacity = needed;
        if (capacity > download->limit + 1)
            capacity = download->limit + 1;
        uint8_t *buffer = realloc(download->data, capacity);
        if (!buffer)
            return 0;
        download->data = buffer;
        download->capacity = capacity;
    }
    memcpy(download->data + download->size, data, bytes);
    download->size += bytes;
    download->data[download->size] = 0;
    return bytes;
}

static int cancel_download(void *opaque, curl_off_t total, curl_off_t received, curl_off_t upload, curl_off_t sent) {
    (void)total;
    (void)received;
    (void)upload;
    (void)sent;
    DukeMusic *music = opaque;
    return SDL_AtomicGet(&music->canceled);
}

static bool fetch(CURL *curl, const char *url, Download *download) {
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)download->limit);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, download);
    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    return result == CURLE_OK && status == 200 && download->size;
}

static char *album_mp3(Download *page) {
    /* The track page keeps the current CDN URL in the audio element. */
    char *tag = strstr((char *)page->data, "<audio id=\"audio\"");
    if (!tag)
        return NULL;
    char *tag_end = strchr(tag, '>');
    char *url = strstr(tag, " src=\"");
    if (!tag_end || !url || url >= tag_end)
        return NULL;
    url += sizeof(" src=\"") - 1;
    char *end = strchr(url, '"');
    if (!end || end > tag_end || end - url < 4)
        return NULL;
    *end = 0;
    const char *scheme = "https://";
    const char *domain = ".vgmtreasurechest.com";
    if (strncmp(url, scheme, strlen(scheme)) || strcmp(end - 4, ".mp3"))
        return NULL;
    char *host = url + strlen(scheme);
    const char *path = strchr(host, '/');
    if (!path || path - host <= (ptrdiff_t)strlen(domain) || strpbrk(host, "@?#\\") ||
        strncmp(path - strlen(domain), domain, strlen(domain)) ||
        strncmp(path, ALBUM_MEDIA_PATH, sizeof(ALBUM_MEDIA_PATH) - 1))
        return NULL;
    return url;
}

static MusicTrack *download_track(DukeMusic *music, unsigned number, const char *path) {
    CURL *curl = curl_easy_init();
    if (!curl)
        return NULL;
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 90L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 10L);
    curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, (long)CURLSSLOPT_NATIVE_CA);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "v64recomp-duke64/1");
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancel_download);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, music);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_download);

    char filename[128], url[512];
    snprintf(filename, sizeof(filename), "%02u. %s.mp3", number, track_titles[number]);
    char *encoded = curl_easy_escape(curl, filename, 0);
    char *slug = encoded ? curl_easy_escape(curl, encoded, 0) : NULL;
    Download page = {.limit = 256 * 1024}, mp3 = {.limit = MAX_MP3_BYTES};
    MusicTrack *track = NULL;
    if (slug && snprintf(url, sizeof(url), "%s%s", ALBUM_URL, slug) < (int)sizeof(url) && fetch(curl, url, &page)) {
        const char *media = album_mp3(&page);
        if (media && fetch(curl, media, &mp3)) {
            track = open_track(mp3.data, mp3.size);
            mp3.data = NULL; /* open_track owns the buffer even when decoding fails. */
            if (track && !write_cache(music->cache_dir, path, track->data, mp3.size))
                fprintf(stderr, "Duke soundtrack: could not cache track %02u under %s\n", number, music->cache_dir);
        }
    }
    curl_free(slug);
    curl_free(encoded);
    free(page.data);
    free(mp3.data);
    curl_easy_cleanup(curl);
    return track;
}

static int load_track(void *opaque) {
    DukeMusic *music = opaque;
    unsigned number = music->worker_track;
    char path[4096];
    int length = snprintf(path, sizeof(path), "%s/%02u.mp3", music->cache_dir, number);
    if (length >= 0 && (size_t)length < sizeof(path)) {
        music->result = read_cache(path);
        if (!music->result && !SDL_AtomicGet(&music->canceled))
            music->result = download_track(music, number, path);
    }
    if (!music->result && !SDL_AtomicGet(&music->canceled))
        fprintf(stderr, "Duke soundtrack: could not load track %02u (%s)\n", number, track_titles[number]);
    SDL_AtomicSet(&music->finished, 1);
    return 0;
}

static void stop_track(DukeMusic *music) {
    if (music->stream)
        SDL_FreeAudioStream(music->stream);
    close_track(music->current);
    music->stream = NULL;
    music->current = NULL;
}

static void select_track(DukeMusic *music, unsigned track, unsigned rate) {
    if (track != music->selected) {
        music->selected = track;
        music->attempted = false;
        stop_track(music);
        if (music->worker && music->worker_track != track)
            SDL_AtomicSet(&music->canceled, 1);
    }
    if (music->worker && SDL_AtomicGet(&music->finished)) {
        SDL_WaitThread(music->worker, NULL);
        music->worker = NULL;
        if (music->result && music->worker_track == track) {
            music->attempted = true;
            music->current = music->result;
            mp3dec_frame_info_t info = music->current->decoder.info;
            music->stream = SDL_NewAudioStream(AUDIO_S16SYS, (Uint8)info.channels, info.hz, AUDIO_S16SYS, 2, (int)rate);
            if (!music->stream)
                stop_track(music);
        } else {
            close_track(music->result);
        }
        music->result = NULL;
    }
    if (track && !music->attempted && !music->worker) {
        music->attempted = true;
        music->worker_track = track;
        SDL_AtomicSet(&music->canceled, 0);
        SDL_AtomicSet(&music->finished, 0);
        music->worker = SDL_CreateThread(load_track, "Duke soundtrack", music);
        if (!music->worker)
            fprintf(stderr, "Duke soundtrack: could not start track loader: %s\n", SDL_GetError());
    }
}

static bool fill_stream(DukeMusic *music, unsigned bytes) {
    mp3dec_ex_t *decoder = &music->current->decoder;
    mp3d_sample_t samples[MINIMP3_MAX_SAMPLES_PER_FRAME];
    while (SDL_AudioStreamAvailable(music->stream) < (int)bytes) {
        size_t count = mp3dec_ex_read(decoder, samples, SDL_arraysize(samples));
        if (!count && !decoder->last_error && !mp3dec_ex_seek(decoder, 0))
            count = mp3dec_ex_read(decoder, samples, SDL_arraysize(samples));
        if (!count || SDL_AudioStreamPut(music->stream, samples, (int)(count * sizeof(*samples))))
            return false;
    }
    return true;
}

DukeMusic *duke_music_create(const char *data_dir) {
    const char *enabled = getenv("RECOMP_DUKE_MUSIC");
    if (enabled && !strcmp(enabled, "0"))
        return NULL;
    DukeMusic *music = calloc(1, sizeof(*music));
    if (!music)
        return NULL;
    int length = snprintf(music->cache_dir, sizeof(music->cache_dir), "%s/music", data_dir);
    if (length < 0 || (size_t)length >= sizeof(music->cache_dir) || curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        free(music);
        return NULL;
    }
    return music;
}

void duke_music_mix(Runtime *rt, void *opaque, int16_t *pcm, unsigned frames, unsigned rate) {
    DukeMusic *music = opaque;
    unsigned state = recomp_load8(rt, DUKE_INPUT_GAME_STATE);
    unsigned level = recomp_load32(rt, DUKE_MUSIC_LOADED_LEVEL);
    bool in_level = (state == 2 || state == 3) && !recomp_load8(rt, DUKE_INPUT_INACTIVE);
    unsigned track = in_level && level < SDL_arraysize(level_tracks) ? level_tracks[level] : 0;
    select_track(music, track, rate);
    int16_t buffer[1024];
    while (music->stream && frames) {
        unsigned count = frames < SDL_arraysize(buffer) / 2 ? frames : SDL_arraysize(buffer) / 2;
        unsigned bytes = count * 2 * sizeof(*buffer);
        if (!fill_stream(music, bytes) || SDL_AudioStreamGet(music->stream, buffer, (int)bytes) != (int)bytes) {
            stop_track(music);
            break;
        }
        SDL_MixAudioFormat((Uint8 *)pcm, (const Uint8 *)buffer, AUDIO_S16SYS, bytes, SDL_MIX_MAXVOLUME / 4);
        pcm += count * 2;
        frames -= count;
    }
}

void duke_music_destroy(DukeMusic *music) {
    if (!music)
        return;
    if (music->worker) {
        SDL_AtomicSet(&music->canceled, 1);
        SDL_WaitThread(music->worker, NULL);
    }
    close_track(music->result);
    stop_track(music);
    curl_global_cleanup();
    free(music);
}
