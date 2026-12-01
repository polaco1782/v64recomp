#define _XOPEN_SOURCE 700
#include "editor_ai.h"
#include "host.h"
#include <SDL.h>
#include <curl/curl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"

typedef struct LocalProxy {
    char url[129], key[258], instance[34];
} LocalProxy;

static FILE *open_local_settings(const char *path) {
#ifdef _WIN32
    wchar_t *wide = recomp_wide_path(path);
    HANDLE handle = wide ? CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                       OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL)
                         : INVALID_HANDLE_VALUE;
    free(wide);
    if (handle == INVALID_HANDLE_VALUE)
        return NULL;
    BY_HANDLE_FILE_INFORMATION info;
    int fd = -1;
    if (GetFileType(handle) == FILE_TYPE_DISK && GetFileInformationByHandle(handle, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
        fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(handle);
        return NULL;
    }
    FILE *file = _fdopen(fd, "rb");
    if (!file)
        _close(fd);
    return file;
#else
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return NULL;
    struct stat info;
    FILE *file = NULL;
    if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_uid == geteuid() && !(info.st_mode & 077))
        file = fdopen(fd, "rb");
    if (!file)
        close(fd);
    return file;
#endif
}

static bool read_line(FILE *file, char *line, int size) {
    if (!fgets(line, size, file))
        return false;
    char *end = strchr(line, '\n');
    if (!end || end == line)
        return false;
    *end = 0;
    return true;
}

static bool read_proxy_key(const char *path, char *key, int size) {
    FILE *file = open_local_settings(path);
    if (!file)
        return false;
    bool ok = read_line(file, key, size) && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    return ok;
}

static bool discover_local_proxy(LocalProxy *proxy) {
    const char *root = getenv("XDG_CONFIG_HOME");
    const char *prefix = "";
    if (!root || !*root) {
        root = getenv("HOME");
        if (!root || !*root)
            root = getenv("USERPROFILE");
        prefix = "/.config";
    }
    char *path = NULL;
    if (!root || !*root || SDL_asprintf(&path, "%s%s/chatgpt-adapter/texture-proxy", root, prefix) < 0)
        return false;
    FILE *file = open_local_settings(path);
    SDL_free(path);
    if (!file)
        return false;
    bool ok = read_line(file, proxy->url, sizeof(proxy->url)) && read_line(file, proxy->key, sizeof(proxy->key)) &&
              read_line(file, proxy->instance, sizeof(proxy->instance)) && fgetc(file) == EOF && !ferror(file) &&
              strlen(proxy->instance) == 32 && strspn(proxy->instance, "0123456789abcdef") == 32;
    fclose(file);
    return ok;
}

typedef struct RemoteProxy {
    char url[512], key[258], certificate[4096];
} RemoteProxy;

/* Explicit per-user selection takes precedence over loopback discovery. */
static bool configured_remote(RemoteProxy *remote) {
    const char *root = getenv("XDG_CONFIG_HOME");
    const char *prefix = "";
    if (!root || !*root) {
        root = getenv("HOME");
        if (!root || !*root)
            root = getenv("USERPROFILE");
        prefix = "/.config";
    }
    char *path = NULL;
    if (!root || !*root || SDL_asprintf(&path, "%s%s/v64recomp/texture-proxy", root, prefix) < 0)
        return false;
    FILE *file = open_local_settings(path);
    SDL_free(path);
    if (!file)
        return false;
    bool ok = read_line(file, remote->url, sizeof(remote->url)) && !strncmp(remote->url, "https://", 8) &&
              read_line(file, remote->key, sizeof(remote->key)) &&
              read_line(file, remote->certificate, sizeof(remote->certificate)) && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    return ok;
}

static bool curl_ready(void) {
    static SDL_SpinLock lock;
    static bool initialized;
    SDL_AtomicLock(&lock);
    if (!initialized)
        initialized = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    bool ready = initialized;
    SDL_AtomicUnlock(&lock);
    return ready;
}

static bool valid_url(CURLU *url, const char *address, bool local_only) {
    char *scheme = NULL, *host = NULL;
    bool ok = url && !curl_url_set(url, CURLUPART_URL, address, CURLU_DISALLOW_USER) &&
              !curl_url_get(url, CURLUPART_SCHEME, &scheme, 0) && !curl_url_get(url, CURLUPART_HOST, &host, 0);
    if (ok) {
        bool loopback =
            (!strncmp(host, "127.", 4) && strspn(host, "0123456789.") == strlen(host)) || !strcmp(host, "[::1]");
        bool local = loopback || !strcmp(host, "localhost");
        ok = (!local_only || loopback) && (!strcmp(scheme, "https") || (local && !strcmp(scheme, "http")));
    }
    curl_free(scheme);
    curl_free(host);
    return ok;
}

static size_t receive_png(char *bytes, size_t size, size_t count, void *opaque) {
    Gles2AiPng *png = opaque;
    if (size && count > (GLES2_TEXTURE_MAX_PNG_BYTES - png->size) / size)
        return 0;
    size_t length = size * count;
    size_t used = png->size + length;
    if (used > png->capacity) {
        size_t capacity = SDL_min((size_t)GLES2_TEXTURE_MAX_PNG_BYTES, SDL_max(used, png->capacity * 2));
        uint8_t *buffer = realloc(png->bytes, capacity);
        if (!buffer)
            return 0;
        png->bytes = buffer;
        png->capacity = capacity;
    }
    if (length)
        memcpy(png->bytes + png->size, bytes, length);
    png->size = used;
    return length;
}

static int cancel_request(void *context, curl_off_t total, curl_off_t received, curl_off_t upload, curl_off_t sent) {
    (void)total;
    (void)received;
    (void)upload;
    (void)sent;
    return SDL_AtomicGet(context) != 0;
}

static bool add_header(struct curl_slist **headers, const char *line) {
    struct curl_slist *next = curl_slist_append(*headers, line);
    if (next)
        *headers = next;
    return next != NULL;
}

typedef struct ProxyProbe {
    const char *instance;
    bool matched;
} ProxyProbe;

static size_t identify_proxy(char *line, size_t size, size_t count, void *opaque) {
    static const char header[] = "x-chatgpt-adapter-instance:";
    ProxyProbe *probe = opaque;
    size_t length = size * count;
    size_t prefix = sizeof(header) - 1;
    if (length > prefix && !SDL_strncasecmp(line, header, prefix)) {
        const char *value = line + prefix, *end = line + length;
        while (value < end && (*value == ' ' || *value == '\t'))
            ++value;
        while (value < end && (end[-1] == '\r' || end[-1] == '\n'))
            --end;
        probe->matched = end - value == 32 && !memcmp(value, probe->instance, 32);
    }
    return length;
}

/* Check the serving instance before sending either the credential or the tile. */
static bool running_proxy(CURL *request, CURLU *address, const char *instance) {
    CURLU *health = curl_url_dup(address);
    if (!health || curl_url_set(health, CURLUPART_PATH, "/health", 0)) {
        curl_url_cleanup(health);
        return false;
    }
    ProxyProbe probe = {.instance = instance};
    curl_easy_setopt(request, CURLOPT_CURLU, health);
    curl_easy_setopt(request, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(request, CURLOPT_CONNECTTIMEOUT, 1L);
    curl_easy_setopt(request, CURLOPT_TIMEOUT, 2L);
    curl_easy_setopt(request, CURLOPT_HEADERFUNCTION, identify_proxy);
    curl_easy_setopt(request, CURLOPT_HEADERDATA, &probe);
    CURLcode code = curl_easy_perform(request);
    long status = 0;
    curl_easy_getinfo(request, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_setopt(request, CURLOPT_HEADERFUNCTION, NULL);
    curl_easy_setopt(request, CURLOPT_HEADERDATA, NULL);
    curl_easy_setopt(request, CURLOPT_NOBODY, 0L);
    curl_easy_setopt(request, CURLOPT_CURLU, address);
    curl_url_cleanup(health);
    return code == CURLE_OK && status == 200 && probe.matched;
}

static const char quota_err[] = "Codex usage exhausted. Check Usage before resuming the AI queue";
static const char busy_err[] = "Texture proxy busy. Resume the AI queue after the current image finishes";
static const char rate_err[] = "Image generation rate limited. Wait before resuming the AI queue";

bool gles2_ai_pause_for_error(const char *error) {
    return error == quota_err || error == busy_err || error == rate_err;
}

static bool response_has_code(const Gles2AiPng *response, const char *code) {
    const size_t length = strlen(code);
    for (size_t i = 0; i + length <= response->size; ++i)
        if (!memcmp(response->bytes + i, code, length))
            return true;
    return false;
}

/* The image route is a sibling of the configured texture route, including
 * when both are mounted under a reverse proxy path prefix. */
static bool select_image_endpoint(CURLU *address) {
    const char suffix[] = "/textures/improve";
    char *path = NULL;
    if (curl_url_get(address, CURLUPART_PATH, &path, 0))
        return false;
    size_t length = strlen(path);
    const char image_suffix[] = "/images/create";
    if (length >= sizeof(image_suffix) - 1 && !strcmp(path + length - (sizeof(image_suffix) - 1), image_suffix)) {
        curl_free(path);
        return true;
    }
    bool ok = length >= sizeof(suffix) - 1 && !strcmp(path + length - (sizeof(suffix) - 1), suffix);
    if (ok) {
        strcpy(path + length - (sizeof(suffix) - 1), "/images/create");
        ok = !curl_url_set(address, CURLUPART_PATH, path, 0);
    }
    curl_free(path);
    return ok;
}

static const char *request_png(const void *source, size_t source_size, SDL_atomic_t *canceled, Gles2AiPng *result) {
    const char *url = getenv("RECOMP_TEXTURE_PROXY_URL");
    const char *key = getenv("RECOMP_TEXTURE_PROXY_KEY");
    const char *key_path = getenv("RECOMP_TEXTURE_PROXY_KEY_FILE");
    const char *ca_path = getenv("RECOMP_TEXTURE_PROXY_CA_FILE");
    char file_key[258];
    if ((!key || !*key) && key_path && *key_path) {
        if (!url || !*url || !read_proxy_key(key_path, file_key, sizeof(file_key)))
            return "Set the proxy URL and provide a readable private proxy key file";
        key = file_key;
    }
    RemoteProxy remote;
    if ((!url || !*url) && (!key || !*key) && (!key_path || !*key_path) && configured_remote(&remote)) {
        url = remote.url;
        key = remote.key;
        if (!ca_path || !*ca_path)
            ca_path = remote.certificate;
    }
    const char *instance = NULL;
    LocalProxy discovered;
    if (!key || !*key) {
        if (!discover_local_proxy(&discovered) || (url && *url && strcmp(url, discovered.url)))
            return url && *url ? "Set RECOMP_TEXTURE_PROXY_KEY for the configured proxy"
                               : "Start the local GPT proxy to improve textures";
        url = discovered.url;
        key = discovered.key;
        instance = discovered.instance;
    }
    if (!key || !*key || strlen(key) > 256 ||
        strspn(key, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~+/=") != strlen(key))
        return "Invalid texture proxy key";
    if (!curl_ready())
        return "Could not initialize the texture proxy connection";

    CURLU *address = curl_url();
    const char *error = "Texture proxy URL must use HTTPS or loopback HTTP";
    if (!valid_url(address, url && *url ? url : "http://127.0.0.1:8787/v1/textures/improve", instance != NULL)) {
        curl_url_cleanup(address);
        return error;
    }

    CURL *request = curl_easy_init();
    struct curl_slist *headers = NULL;
    error = "Could not prepare the texture proxy request";
    if (!request)
        goto done;
    curl_easy_setopt(request, CURLOPT_CURLU, address);
    curl_easy_setopt(request, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(request, CURLOPT_PROXY, "");
    curl_easy_setopt(request, CURLOPT_NOSIGNAL, 1L);
    if (ca_path && *ca_path)
        curl_easy_setopt(request, CURLOPT_CAINFO, ca_path);
#ifdef _WIN32
    curl_easy_setopt(request, CURLOPT_SSL_OPTIONS, (long)CURLSSLOPT_NATIVE_CA);
#endif
    curl_easy_setopt(request, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(request, CURLOPT_XFERINFOFUNCTION, cancel_request);
    curl_easy_setopt(request, CURLOPT_XFERINFODATA, canceled);
    if (instance && !running_proxy(request, address, instance)) {
        error = "Start the local GPT proxy to improve textures";
        goto done;
    }

    if (!select_image_endpoint(address)) {
        error = "AI rebuild needs a proxy URL ending in /textures/improve or /images/create";
        goto done;
    }
    char authorization[sizeof("Authorization: Bearer ") + 256];
    SDL_snprintf(authorization, sizeof(authorization), "Authorization: Bearer %s", key);
    if (!add_header(&headers, "Content-Type: application/json") || !add_header(&headers, authorization))
        goto done;
    curl_easy_setopt(request, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(request, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(request, CURLOPT_TIMEOUT, 620L);
    curl_easy_setopt(request, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)GLES2_TEXTURE_MAX_PNG_BYTES);
    curl_easy_setopt(request, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)source_size);
    curl_easy_setopt(request, CURLOPT_POSTFIELDS, source);
    curl_easy_setopt(request, CURLOPT_WRITEFUNCTION, receive_png);
    curl_easy_setopt(request, CURLOPT_WRITEDATA, result);

    CURLcode code = curl_easy_perform(request);
    long status = 0;
    curl_easy_getinfo(request, CURLINFO_RESPONSE_CODE, &status);
    if (code == CURLE_OPERATION_TIMEDOUT || status == 504)
        error = "Texture proxy timed out";
    else if (code == CURLE_ABORTED_BY_CALLBACK)
        error = "Texture request canceled";
    else if (code == CURLE_FILESIZE_EXCEEDED || code == CURLE_WRITE_ERROR)
        error = "Could not buffer the texture proxy response within 16 MiB";
    else if (code != CURLE_OK)
        error = "Could not reach the texture proxy. Check its URL and TLS certificate";
    else if (status == 200)
        error = NULL;
    else if (status == 401 || status == 403)
        error = "Texture proxy rejected the local API key";
    else if (status == 404 || status == 405)
        error = "AI rebuild needs the proxy image endpoint /v1/images/create";
    else if (status == 429)
        error = response_has_code(result, "\"code\":\"image_quota_exhausted\"") ? quota_err
                : response_has_code(result, "\"code\":\"image_busy\"")          ? busy_err
                                                                                : rate_err;
    else if (status == 502 || status == 503)
        error = "Texture proxy failed. Check Codex sign-in and image generation on its host";
    else
        error = "Texture proxy rejected the request";
done:
    curl_easy_cleanup(request);
    curl_slist_free_all(headers);
    curl_url_cleanup(address);
    return error;
}

static uint32_t png_u32(const uint8_t *word) {
    return (uint32_t)word[0] << 24 | (uint32_t)word[1] << 16 | (uint32_t)word[2] << 8 | word[3];
}

static bool png_checksums_valid(const Gles2AiPng *png) {
    static const uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (png->size < sizeof(signature) || memcmp(png->bytes, signature, sizeof(signature)))
        return false;
    const uint8_t *chunk = png->bytes + sizeof(signature);
    size_t remaining = png->size - sizeof(signature);
    while (remaining >= 12) {
        size_t length = png_u32(chunk);
        if (length > remaining - 12 || mz_crc32(0, chunk + 4, length + 4) != png_u32(chunk + 8 + length))
            return false;
        if (!memcmp(chunk + 4, "IEND", 4))
            return length == 0 && remaining == 12;
        chunk += length + 12;
        remaining -= length + 12;
    }
    return false;
}

/* Average over the output pixel's source footprint in premultiplied alpha.
 * A one-pixel minimum footprint gives bilinear interpolation when enlarging. */
static void resize_rgba(const Gles2PackImage *src, unsigned stride, const Gles2PackImage *dst) {
    float sx = (float)src->width / dst->width, sy = (float)src->height / dst->height;
    float span_x = fmaxf(sx, 1), span_y = fmaxf(sy, 1);
    for (unsigned y = 0; y < dst->height; ++y) {
        float top = (y + 0.5f) * sy - span_y * 0.5f, bottom = top + span_y;
        for (unsigned x = 0; x < dst->width; ++x) {
            float left = (x + 0.5f) * sx - span_x * 0.5f, right = left + span_x;
            float sums[4] = {0};
            for (int j = (int)floorf(top); j < (int)ceilf(bottom); ++j) {
                float wy = fminf(bottom, j + 1.0f) - fmaxf(top, j);
                size_t row = (size_t)SDL_clamp(j, 0, (int)src->height - 1) * stride;
                for (int i = (int)floorf(left); i < (int)ceilf(right); ++i) {
                    float wx = fminf(right, i + 1.0f) - fmaxf(left, i);
                    const uint8_t *pixel = src->pixels + 4 * (row + SDL_clamp(i, 0, (int)src->width - 1));
                    float alpha = wx * wy * pixel[3];
                    for (unsigned c = 0; c < 3; ++c)
                        sums[c] += alpha * pixel[c];
                    sums[3] += alpha;
                }
            }
            uint8_t *pixel = dst->pixels + 4 * ((size_t)y * dst->width + x);
            for (unsigned c = 0; c < 3; ++c)
                pixel[c] = sums[3] > 0 ? (uint8_t)SDL_clamp(lroundf(sums[c] / sums[3]), 0L, 255L) : 0;
            pixel[3] = (uint8_t)SDL_clamp(lroundf(sums[3] / (span_x * span_y)), 0L, 255L);
        }
    }
}

static SDL_Rect scale_bounds(SDL_Rect r, unsigned width, unsigned height, unsigned side) {
    unsigned x = (r.x * side + width / 2) / width;
    unsigned y = (r.y * side + height / 2) / height;
    unsigned end_x = ((r.x + r.w) * side + width / 2) / width;
    unsigned end_y = ((r.y + r.h) * side + height / 2) / height;
    return (SDL_Rect){(int)x, (int)y, (int)(end_x - x), (int)(end_y - y)};
}

typedef struct TileSheet {
    SDL_Rect cells[GLES2_AI_MAX_SET];
    unsigned side, scale;
    Gles2AiLayout arrangement;
} TileSheet;

/* Wide slices of a sprite stack vertically. Keep native proportions and
 * center the assembled art in the square image canvas. */
static TileSheet layout_set(const Gles2AiTile *tiles, unsigned count, Gles2AiLayout arrangement) {
    TileSheet sheet = {0};
    bool wide_strips = true, tall_strips = true;
    for (unsigned i = 0; i < count; ++i) {
        Gles2PackImage tile = tiles[i].native;
        wide_strips &= tile.width == tiles[0].native.width && tile.width >= 2 * tile.height;
        tall_strips &= tile.height == tiles[0].native.height && tile.height >= 2 * tile.width;
    }
    if (arrangement == GLES2_AI_AUTO && (wide_strips || tall_strips))
        arrangement = wide_strips ? GLES2_AI_COLUMN : GLES2_AI_ROW;
    sheet.arrangement = arrangement;
    unsigned cols = arrangement == GLES2_AI_COLUMN ? 1 : arrangement == GLES2_AI_ROW ? count : count == 4 ? 2 : 3;
    unsigned gutter = arrangement == GLES2_AI_FRAMES ? 2 : 0;
    unsigned x = 0, y = 0, width = 0, height = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (i % cols == 0) {
            x = 0;
            y = i ? height + gutter : 0;
        }
        Gles2PackImage native = tiles[i].native;
        sheet.cells[i] = (SDL_Rect){(int)x, (int)y, (int)native.width, (int)native.height};
        x += native.width;
        width = SDL_max(width, x);
        x += gutter;
        height = SDL_max(height, y + native.height);
    }
    sheet.side = SDL_max(width, height);
    for (unsigned i = 0; i < count; ++i) {
        sheet.cells[i].x += (sheet.side - width) / 2;
        sheet.cells[i].y += (sheet.side - height) / 2;
    }
    /* Enlarge the actual reference before sending it through image tokenization.
     * Integer replication keeps every source texel and cut boundary exact. */
    sheet.scale = (512 + sheet.side - 1) / sheet.side;
    sheet.side *= sheet.scale;
    for (unsigned i = 0; i < count; ++i) {
        SDL_Rect *r = &sheet.cells[i];
        r->x *= sheet.scale;
        r->y *= sheet.scale;
        r->w *= sheet.scale;
        r->h *= sheet.scale;
    }
    return sheet;
}

static void *encode_set_png(const Gles2AiTile *tiles, unsigned count, const TileSheet *layout, size_t *size) {
    unsigned side = layout->side;
    uint8_t *sheet = calloc((size_t)side * side, 4);
    if (!sheet)
        return NULL;
    for (unsigned i = 0; i < count; ++i) {
        Gles2PackImage tile = tiles[i].native;
        SDL_Rect r = layout->cells[i];
        for (int y = 0; y < r.h; ++y) {
            uint8_t *dst = sheet + 4 * ((size_t)(r.y + y) * side + r.x);
            const uint8_t *row = tile.pixels + 4 * (size_t)(y / layout->scale) * tile.width;
            for (int x = 0; x < r.w; ++x)
                memcpy(dst + 4 * x, row + 4 * (x / layout->scale), 4);
        }
    }
    void *png = tdefl_write_image_to_png_file_in_memory(sheet, side, side, 4, size);
    free(sheet);
    return png;
}

static char *rebuild_request_body(const uint8_t *png, size_t png_size, unsigned count, const TileSheet *layout,
                                  const char *feedback, size_t *body_size) {
    unsigned side = layout->side;
    char bounds[GLES2_AI_MAX_SET * 32 + 1];
    size_t used = 0;
    for (unsigned i = 0; i < count; ++i) {
        SDL_Rect r = layout->cells[i];
        int written = snprintf(bounds + used, sizeof(bounds) - used, " (%d,%d,%d,%d)", r.x, r.y, r.w, r.h);
        if (written < 0 || (size_t)written >= sizeof(bounds) - used)
            return NULL;
        used += (size_t)written;
    }
    const char *assembly =
        count == 1                               ? "This is a single texture."
        : layout->arrangement == GLES2_AI_FRAMES ? "These are successive animation frames. Keep each pose in its own "
                                                   "cell. Match the materials and stationary details between frames."
        : layout->arrangement == GLES2_AI_COLUMN ? "The pieces run top to bottom. Rebuild the assembled artwork as a "
                                                   "whole so contours and shading continue across horizontal cuts."
        : layout->arrangement == GLES2_AI_ROW
            ? "The pieces run left to right. Rebuild the assembled artwork as a whole so contours and shading continue "
              "across vertical cuts."
            : "These are related texture pieces in reading order. Match materials and repeated features across the "
              "set, preserving the distinct contents of each piece.";
    char prefix[2400];
    int length =
        snprintf(prefix, sizeof(prefix),
                 "{\"prompt\":\"Fully redraw this low-resolution game art as a finished high-definition texture. "
                 "Use the supplied image as a registration template. Reconstruct crisp contours, clean lettering, "
                 "material texture and shading at full output resolution. The enlarged pixel blocks indicate "
                 "positions and colors, not the desired rendering style. %s "
                 "The %u by %u reference canvas has %u occupied rectangle(s), given as (left,top,width,height):%s. "
                 "Return one high-resolution square image. Keep every boundary, silhouette, feature center, "
                 "letter, motif count, orientation and spacing at the same fractional coordinates. "
                 "Resolve curved and diagonal silhouettes into smooth high-resolution contours with antialiased alpha. "
                 "Follow the shape through the reference's pixel steps. Keep sharp corners, thin features and cutouts. "
                 "Keep transparent areas clear. Preserve original text and palette. Fill only the occupied rectangles. "
                 "Do not add gutters, labels or borders. Check the redraw against the reference at native scale before "
                 "saving. %s"
                 "\",\"image_base64\":\"",
                 assembly, side, side, count, bounds, feedback);
    if (length < 0 || (size_t)length >= sizeof(prefix) || png_size > 5 * 1024 * 1024)
        return NULL;
    *body_size = (size_t)length + ((png_size + 2) / 3) * 4 + 2;
    char *body = malloc(*body_size + 1);
    if (!body)
        return NULL;
    memcpy(body, prefix, length);
    char *out = body + length;
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < png_size; i += 3) {
        unsigned bits = (unsigned)png[i] << 16;
        if (i + 1 < png_size)
            bits |= (unsigned)png[i + 1] << 8;
        if (i + 2 < png_size)
            bits |= png[i + 2];
        *out++ = alphabet[bits >> 18];
        *out++ = alphabet[(bits >> 12) & 63];
        *out++ = i + 1 < png_size ? alphabet[(bits >> 6) & 63] : '=';
        *out++ = i + 2 < png_size ? alphabet[bits & 63] : '=';
    }
    memcpy(out, "\"}", 3);
    return body;
}

/* Compare at native resolution, where new sub-texel detail averages away.
 * Center each color channel independently so a change in contrast or lighting
 * can pass when the drawing still occupies the same coordinates. */
static bool misplaced_block(const Gles2PackImage *native, const Gles2PackImage *sample, SDL_Rect block,
                            unsigned *tested) {
    double nsum[3] = {0}, gsum[3] = {0}, nn = 0, gg = 0, ng = 0;
    unsigned count = 0;
    for (int y = block.y; y < block.y + block.h; ++y)
        for (int x = block.x; x < block.x + block.w; ++x) {
            size_t offset = 4 * ((size_t)y * native->width + x);
            const uint8_t *n = native->pixels + offset, *g = sample->pixels + offset;
            if (!n[3] || !g[3])
                continue;
            ++count;
            for (unsigned c = 0; c < 3; ++c) {
                nsum[c] += n[c];
                gsum[c] += g[c];
                nn += n[c] * n[c];
                gg += g[c] * g[c];
                ng += n[c] * g[c];
            }
        }
    if (!count)
        return false;
    ++*tested;
    double color_error = 0;
    for (unsigned c = 0; c < 3; ++c) {
        nn -= nsum[c] * nsum[c] / count;
        gg -= gsum[c] * gsum[c] / count;
        ng -= nsum[c] * gsum[c] / count;
        color_error += fabs(nsum[c] - gsum[c]);
    }
    if (color_error > 3 * 65 * count)
        return true;
    if (nn < 3 * 16 * 16 * count)
        return false;
    return gg < 0.04 * nn || ng < 0.5 * sqrt(nn * gg);
}

static const char *alignment_issue(const Gles2PackImage *native, const Gles2PackImage *sample) {
    uint64_t intersection = 0, combined = 0, clear = 0, filled = 0;
    for (size_t i = 3; i < (size_t)native->width * native->height * 4; i += 4) {
        unsigned a = native->pixels[i], b = sample->pixels[i];
        intersection += SDL_min(a, b);
        combined += SDL_max(a, b);
        clear += 255 - a;
        if (b > a)
            filled += b - a;
    }
    if (intersection * 100 < combined * 82 || (clear >= 4 * 255 && filled * 100 > clear * 30))
        return "the transparent outline or cutouts moved";
    unsigned tested = 0, misplaced = 0;
    for (unsigned y = 0; y < native->height; y += 8)
        for (unsigned x = 0; x < native->width; x += 8) {
            SDL_Rect block = {(int)x, (int)y, (int)SDL_min(8u, native->width - x),
                              (int)SDL_min(8u, native->height - y)};
            misplaced += misplaced_block(native, sample, block, &tested);
        }
    return misplaced * 5 > tested ? "the colors or main features moved inside the tile" : NULL;
}

/* A plain enlargement can pass every alignment test. Compare quarter-texel
 * samples near native edges against both point and bilinear reconstructions.
 * Flat swatches and translucent boundaries carry too little evidence here. */
static bool plain_enlargement(const Gles2PackImage *native, Gles2PackImage cell, unsigned stride) {
    double point_error = 0, linear_error = 0;
    unsigned samples = 0;
    for (unsigned y = 0; y + 1 < native->height; ++y)
        for (unsigned x = 0; x + 1 < native->width; ++x) {
            const uint8_t *a = native->pixels + 4 * ((size_t)y * native->width + x);
            const uint8_t *b = a + 4, *d = a + 4 * native->width, *e = d + 4;
            if ((a[3] & b[3] & d[3] & e[3]) != 255)
                continue;
            int contrast = 0;
            for (unsigned c = 0; c < 3; ++c)
                contrast = SDL_max(contrast, SDL_max(abs(a[c] - b[c]), SDL_max(abs(a[c] - d[c]), abs(a[c] - e[c]))));
            if (contrast < 16)
                continue;
            for (unsigned j = 0; j < 2; ++j)
                for (unsigned i = 0; i < 2; ++i) {
                    unsigned gx = ((4 * x + 3 + 2 * i) * cell.width) / (4 * native->width);
                    unsigned gy = ((4 * y + 3 + 2 * j) * cell.height) / (4 * native->height);
                    double fx = (gx + 0.5) * native->width / cell.width - 0.5 - x;
                    double fy = (gy + 0.5) * native->height / cell.height - 0.5 - y;
                    const uint8_t *pixel = cell.pixels + 4 * ((size_t)gy * stride + gx);
                    const uint8_t *nearest = fy < 0.5 ? (fx < 0.5 ? a : b) : (fx < 0.5 ? d : e);
                    for (unsigned c = 0; c < 3; ++c) {
                        double linear = (1 - fy) * ((1 - fx) * a[c] + fx * b[c]) + fy * ((1 - fx) * d[c] + fx * e[c]);
                        point_error += abs(pixel[c] - nearest[c]);
                        linear_error += fabs(pixel[c] - linear);
                    }
                    ++samples;
                }
        }
    return samples >= 16 && fmin(point_error, linear_error) < 3.0 * samples * 2.0;
}

/* At a shared cut, an originally continuous run must not acquire a new color
 * step. Edges between intentionally different materials are left independent. */
static bool broken_join(const Gles2AiTile *a, const Gles2AiTile *b, Gles2PackImage ga, Gles2PackImage gb, SDL_Rect ra,
                        SDL_Rect rb, unsigned scale) {
    bool across = ra.x + ra.w == rb.x, down = ra.y + ra.h == rb.y;
    if (!across && !down)
        return false;
    int start = across ? SDL_max(ra.y, rb.y) : SDL_max(ra.x, rb.x);
    int end = across ? SDL_min(ra.y + ra.h, rb.y + rb.h) : SDL_min(ra.x + ra.w, rb.x + rb.w);
    unsigned run = 0;
    for (int pos = start; pos < end; pos += (int)scale) {
        size_t ia =
            across ? (pos - ra.y) / scale * ga.width + ga.width - 1 : (ga.height - 1) * ga.width + (pos - ra.x) / scale;
        size_t ib = across ? (pos - rb.y) / scale * gb.width : (pos - rb.x) / scale;
        const uint8_t *na = a->native.pixels + 4 * ia, *nb = b->native.pixels + 4 * ib;
        const uint8_t *pa = ga.pixels + 4 * ia, *pb = gb.pixels + 4 * ib;
        int original = 0, generated = 0;
        for (unsigned c = 0; c < 3; ++c) {
            original += abs(na[c] - nb[c]);
            generated += abs(pa[c] - pb[c]);
        }
        if (na[3] >= 192 && nb[3] >= 192 && original < 3 * 32 && generated > original + 3 * 48) {
            if (++run == 3)
                return true;
        } else
            run = 0;
    }
    return false;
}

/* Let the redraw place its contour within one native texel of an alpha edge.
 * Uniform regions retain their original opacity, including translucent materials. */
static void preserve_alpha_regions(Gles2PackImage native, Gles2PackImage resized) {
    for (unsigned y = 0; y < native.height; ++y) {
        for (unsigned x = 0; x < native.width; ++x) {
            const uint8_t *source = native.pixels + 4 * ((size_t)y * native.width + x);
            uint8_t lo = source[3], hi = source[3];
            for (unsigned j = y ? y - 1 : 0; j <= SDL_min(y + 1, native.height - 1); ++j) {
                for (unsigned i = x ? x - 1 : 0; i <= SDL_min(x + 1, native.width - 1); ++i) {
                    uint8_t alpha = native.pixels[4 * ((size_t)j * native.width + i) + 3];
                    lo = SDL_min(lo, alpha);
                    hi = SDL_max(hi, alpha);
                }
            }
            if (lo == 0 && hi == 255)
                continue;
            for (unsigned dy = 0; dy < GLES2_AI_SCALE; ++dy) {
                uint8_t *pixel =
                    resized.pixels + 4 * (((size_t)y * GLES2_AI_SCALE + dy) * resized.width + x * GLES2_AI_SCALE);
                for (unsigned dx = 0; dx < GLES2_AI_SCALE; ++dx, pixel += 4) {
                    if (pixel[3] < lo) {
                        for (unsigned c = 0; c < 3; ++c)
                            pixel[c] = (pixel[c] * pixel[3] + source[c] * (lo - pixel[3])) / lo;
                    }
                    pixel[3] = SDL_clamp(pixel[3], lo, hi);
                }
            }
        }
    }
}

static const char *finish_tile(Gles2AiTile *tile, Gles2PackImage framed, unsigned stride, Gles2AiPng *result) {
    unsigned width = tile->native.width, height = tile->native.height;
    Gles2PackImage resized = {.width = width * GLES2_AI_SCALE, .height = height * GLES2_AI_SCALE};
    resized.pixels = malloc((size_t)resized.width * resized.height * 4);
    if (!resized.pixels)
        return "Could not allocate the resized AI texture";
    if (framed.width == resized.width && framed.height == resized.height) {
        for (unsigned y = 0; y < resized.height; ++y)
            memcpy(resized.pixels + 4 * (size_t)y * resized.width, framed.pixels + 4 * (size_t)y * stride,
                   resized.width * 4);
    } else {
        resize_rgba(&framed, stride, &resized);
    }
    preserve_alpha_regions(tile->native, resized);
    result->bytes =
        tdefl_write_image_to_png_file_in_memory(resized.pixels, resized.width, resized.height, 4, &result->size);
    if (!result->bytes || result->size > GLES2_TEXTURE_MAX_PNG_BYTES) {
        gles2_texture_pack_free_image(&resized);
        return "Could not encode the resized texture within 16 MiB";
    }
    tile->improved = resized;
    return NULL;
}

static const char *rebuild_sheet(Gles2AiTile *tiles, unsigned count, const TileSheet *layout, Gles2PackImage decoded,
                                 SDL_atomic_t *canceled, Gles2AiPng *results, char feedback[256]) {
    unsigned native_side = layout->side / layout->scale;
    if (decoded.width != decoded.height ||
        decoded.width < SDL_max(native_side, SDL_min(512u, native_side * GLES2_AI_SCALE))) {
        snprintf(feedback, 256,
                 "The previous output changed the canvas proportions or was too small. Return the entire square sheet "
                 "in high resolution.");
        return "AI changed the sheet dimensions";
    }
    Gles2PackImage cells[GLES2_AI_MAX_SET], samples[GLES2_AI_MAX_SET] = {0};
    const char *error = NULL;
    for (unsigned i = 0; !error && i < count; ++i) {
        SDL_Rect r = scale_bounds(layout->cells[i], layout->side, layout->side, decoded.width);
        cells[i] = (Gles2PackImage){decoded.pixels + 4 * ((size_t)r.y * decoded.width + r.x), r.w, r.h};
        Gles2PackImage native = tiles[i].native;
        samples[i] = (Gles2PackImage){malloc((size_t)native.width * native.height * 4), native.width, native.height};
        if (!samples[i].pixels) {
            error = "Could not allocate texture alignment samples";
            break;
        }
        resize_rgba(&cells[i], decoded.width, &samples[i]);
        const char *issue = alignment_issue(&native, &samples[i]);
        if (issue) {
            snprintf(feedback, 256,
                     "Correct rectangle %u: %s in the previous redraw. Follow the source positions precisely.", i + 1,
                     issue);
            error = "AI redraw did not match the native texture layout";
        }
        if (!error && plain_enlargement(&native, cells[i], decoded.width)) {
            snprintf(feedback, 256,
                     "Rectangle %u looks like a simple enlargement. Reconstruct its edges and surface with new "
                     "high-resolution artwork in the same positions.",
                     i + 1);
            error = "AI returned an enlargement without a visible redraw";
        }
        bool joined = layout->arrangement == GLES2_AI_ROW || layout->arrangement == GLES2_AI_COLUMN;
        for (unsigned j = 0; !error && joined && j < i; ++j)
            if (broken_join(&tiles[j], &tiles[i], samples[j], samples[i], layout->cells[j], layout->cells[i],
                            layout->scale)) {
                snprintf(feedback, 256,
                         "Keep the shared edge between rectangles %u and %u continuous. The previous redraw introduced "
                         "a visible seam.",
                         j + 1, i + 1);
                error = "AI redraw introduced a seam between tiles";
            }
    }
    for (unsigned i = 0; i < count; ++i)
        free(samples[i].pixels);
    for (unsigned i = 0; !error && i < count; ++i)
        error = SDL_AtomicGet(canceled) ? "Texture request canceled"
                                        : finish_tile(&tiles[i], cells[i], decoded.width, &results[i]);
    return error;
}

const char *gles2_ai_proxy_improve(Gles2AiTile *tiles, unsigned count, Gles2AiLayout arrangement,
                                   SDL_atomic_t *canceled, Gles2AiPng *results) {
    TileSheet layout = layout_set(tiles, count, arrangement);
    size_t png_size = 0;
    void *png = encode_set_png(tiles, count, &layout, &png_size);
    if (!png)
        return "Could not encode the native texture reference";
    char feedback[256] = "";
    const char *error = NULL;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (SDL_AtomicGet(canceled)) {
            error = "Texture request canceled";
            break;
        }
        size_t size = 0;
        char *json = rebuild_request_body(png, png_size, count, &layout, feedback, &size);
        feedback[0] = 0;
        Gles2AiPng response = {0};
        error = json ? request_png(json, size, canceled, &response) : "Could not prepare the texture rebuild request";
        free(json);
        Gles2PackImage decoded = {0};
        if (!error &&
            (!png_checksums_valid(&response) || !gles2_texture_decode_ai_png(response.bytes, response.size, &decoded)))
            error = "Texture proxy returned an invalid PNG";
        free(response.bytes);
        if (!error)
            error = rebuild_sheet(tiles, count, &layout, decoded, canceled, results, feedback);
        gles2_texture_pack_free_image(&decoded);
        if (!feedback[0])
            break;
    }
    mz_free(png);
    return error;
}
