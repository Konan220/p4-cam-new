#include "core/media.h"

#include <ctype.h>
#include <string.h>

static int text_equals_ci(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int text_contains_ci(const char *text, const char *needle)
{
    size_t needle_len;
    const char *p;
    if (!text || !needle) return 0;
    needle_len = strlen(needle);
    if (needle_len == 0) return 1;
    for (p = text; *p; p++) {
        size_t i;
        for (i = 0; i < needle_len; i++) {
            if (!p[i]) return 0;
            if (tolower((unsigned char)p[i]) != tolower((unsigned char)needle[i])) break;
        }
        if (i == needle_len) return 1;
    }
    return 0;
}

const char *app_video_codec_name(app_video_codec_t codec)
{
    switch (codec) {
        case APP_VIDEO_CODEC_H264: return "h264";
        case APP_VIDEO_CODEC_H265: return "h265";
        default: return "unknown";
    }
}

app_video_codec_t app_video_codec_from_string(const char *text)
{
    if (!text || !text[0]) return APP_VIDEO_CODEC_UNKNOWN;
    if (text_equals_ci(text, "h264") || text_equals_ci(text, "avc") ||
        text_equals_ci(text, "video/h264") || text_equals_ci(text, "video/avc")) {
        return APP_VIDEO_CODEC_H264;
    }
    if (text_equals_ci(text, "h265") || text_equals_ci(text, "hevc") ||
        text_equals_ci(text, "video/h265") || text_equals_ci(text, "video/hevc")) {
        return APP_VIDEO_CODEC_H265;
    }
    /* SDP scanning: prefer H264 over H265 */
    if (text_contains_ci(text, "h264") || text_contains_ci(text, "avc")) return APP_VIDEO_CODEC_H264;
    if (text_contains_ci(text, "h265") || text_contains_ci(text, "hevc")) return APP_VIDEO_CODEC_H265;
    return APP_VIDEO_CODEC_UNKNOWN;
}
