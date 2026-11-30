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

    char authorization[sizeof("Authorization: Bearer ") + 256];
    SDL_snprintf(authorization, sizeof(authorization), "Authorization: Bearer %s", key);
    if (!add_header(&headers, "Content-Type: image/png") || !add_header(&headers, authorization))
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
        error = "Texture endpoint unavailable. Check the proxy version and URL";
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
static void resize_rgba(const Gles2PackImage *src, const Gles2PackImage *dst) {
    float sx = (float)src->width / dst->width, sy = (float)src->height / dst->height;
    float span_x = fmaxf(sx, 1), span_y = fmaxf(sy, 1);
    for (unsigned y = 0; y < dst->height; ++y) {
        float top = (y + 0.5f) * sy - span_y * 0.5f, bottom = top + span_y;
        for (unsigned x = 0; x < dst->width; ++x) {
            float left = (x + 0.5f) * sx - span_x * 0.5f, right = left + span_x;
            float sums[4] = {0};
            for (int j = (int)floorf(top); j < (int)ceilf(bottom); ++j) {
                float wy = fminf(bottom, j + 1.0f) - fmaxf(top, j);
                size_t row = (size_t)SDL_clamp(j, 0, (int)src->height - 1) * src->width;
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

const char *gles2_ai_proxy_improve(const uint8_t *rgba, unsigned width, unsigned height, SDL_atomic_t *canceled,
                                   Gles2PackImage *image, Gles2AiPng *result) {
    size_t source_size = 0;
    void *source = tdefl_write_image_to_png_file_in_memory(rgba, width, height, 4, &source_size);
    if (!source)
        return "Could not encode the native tile for the texture proxy";
    const char *error = request_png(source, source_size, canceled, result);
    mz_free(source);
    if (error)
        return error;

    Gles2PackImage decoded;
    if (!png_checksums_valid(result) || !gles2_texture_decode_ai_png(result->bytes, result->size, &decoded))
        return "Texture proxy returned an invalid PNG";
    Gles2PackImage resized = {.width = width * GLES2_AI_SCALE, .height = height * GLES2_AI_SCALE};
    if (decoded.width == resized.width && decoded.height == resized.height) {
        resized.pixels = decoded.pixels;
    } else {
        resized.pixels = malloc((size_t)resized.width * resized.height * 4);
        if (!resized.pixels) {
            gles2_texture_pack_free_image(&decoded);
            return "Could not allocate the resized AI texture";
        }
        resize_rgba(&decoded, &resized);
        gles2_texture_pack_free_image(&decoded);
    }
    /* The native mask is authoritative. Generated color may improve with
     * resolution, but must not fill transparent regions or add new holes. */
    for (unsigned y = 0; y < resized.height; ++y)
        for (unsigned x = 0; x < resized.width; ++x)
            resized.pixels[4 * ((size_t)y * resized.width + x) + 3] =
                rgba[4 * ((size_t)(y / GLES2_AI_SCALE) * width + x / GLES2_AI_SCALE) + 3];
    free(result->bytes);
    result->bytes =
        tdefl_write_image_to_png_file_in_memory(resized.pixels, resized.width, resized.height, 4, &result->size);
    if (!result->bytes || result->size > GLES2_TEXTURE_MAX_PNG_BYTES) {
        gles2_texture_pack_free_image(&resized);
        return "Could not encode the resized texture within 16 MiB";
    }
    *image = resized;
    return NULL;
}
