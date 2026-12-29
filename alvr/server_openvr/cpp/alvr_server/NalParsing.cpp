
#include "Logger.h"
#include "Utils.h"
#include "bindings.h"
#include <mutex>
#include <string.h>

static const char NAL_PREFIX_3B[] = { 0x00, 0x00, 0x01 };
static const char NAL_PREFIX_4B[] = { 0x00, 0x00, 0x00, 0x01 };

static const unsigned char H264_NAL_TYPE_SPS = 7;
static const unsigned char HEVC_NAL_TYPE_VPS = 32;

static const unsigned char H264_NAL_TYPE_AUD = 9;
static const unsigned char HEVC_NAL_TYPE_AUD = 35;

int8_t getNalPrefixSize(const unsigned char* buf) {
    if (memcmp(buf, NAL_PREFIX_3B, sizeof(NAL_PREFIX_3B)) == 0) {
        return sizeof(NAL_PREFIX_3B);
    } else if (memcmp(buf, NAL_PREFIX_4B, sizeof(NAL_PREFIX_4B)) == 0) {
        return sizeof(NAL_PREFIX_4B);
    } else {
        return -1;
    }
}

/*
Sends the (VPS + )SPS + PPS video configuration headers from H.264 or H.265 stream as a sequence of
NALs. (VPS + )SPS + PPS have short size (8bytes + 28bytes in some environment), so we can assume
SPS + PPS is contained in first fragment.
*/
bool sendHeaders(int codec, unsigned char*& buf, int& len, int nalNum) {
    unsigned char* cursor = buf;
    int headersLen = 0;
    int foundHeaders = -1; // Offset by 1 header to find the length until the next header

    while (headersLen <= len) {
        if (headersLen + sizeof(NAL_PREFIX_4B) > (unsigned)len) {
            cursor++;
            headersLen++;
            continue;
        }
        int8_t prefixSize = getNalPrefixSize(cursor);
        if (prefixSize == -1) {
            cursor++;
            headersLen++;
            continue;
        }
        foundHeaders++;
        if (foundHeaders == nalNum) {
            break;
        }
        headersLen += prefixSize;
        cursor += prefixSize;
    }

    if (foundHeaders != nalNum) {
        return false;
    }

    SetVideoConfigNals((const unsigned char*)buf, headersLen, codec);

    // move the cursor forward excluding config NALs
    buf = cursor;
    len -= headersLen;
    return true;
}

bool processH264Nals(unsigned char*& buf, int& len) {
    int8_t prefixSize = getNalPrefixSize(buf);
    if (prefixSize < 0 || prefixSize >= len) {
        return false;
    }
    unsigned char nalType = buf[prefixSize] & 0x1F;

    if (nalType == H264_NAL_TYPE_AUD && len > prefixSize * 2 + 2) {
        buf += prefixSize + 2;
        len -= prefixSize + 2;
        prefixSize = getNalPrefixSize(buf);
        if (prefixSize < 0 || prefixSize >= len) {
            return false;
        }
        nalType = buf[prefixSize] & 0x1F;
    }
    if (nalType == H264_NAL_TYPE_SPS) {
        return sendHeaders(ALVR_CODEC_H264, buf, len, 2); // 2 headers SPS and PPS
    }
    return false;
}

bool processHevcNals(unsigned char*& buf, int& len) {
    int8_t prefixSize = getNalPrefixSize(buf);
    if (prefixSize < 0 || prefixSize >= len) {
        return false;
    }
    unsigned char nalType = (buf[prefixSize] >> 1) & 0x3F;

    if (nalType == HEVC_NAL_TYPE_AUD && len > prefixSize * 2 + 3) {
        buf += prefixSize + 3;
        len -= prefixSize + 3;
        prefixSize = getNalPrefixSize(buf);
        if (prefixSize < 0 || prefixSize >= len) {
            return false;
        }
        nalType = (buf[prefixSize] >> 1) & 0x3F;
    }
    if (nalType == HEVC_NAL_TYPE_VPS) {
        return sendHeaders(ALVR_CODEC_HEVC, buf, len, 3); // 3 headers VPS, SPS and PPS
    }
    return false;
}

bool StartsWithConfigHeader(int codec, const unsigned char* buf, int len) {
    if (!buf || (unsigned)len < sizeof(NAL_PREFIX_4B) + 1) {
        return false;
    }
    int8_t prefixSize = getNalPrefixSize(buf);
    if (prefixSize < 0 || prefixSize >= len) {
        return false;
    }
    if (codec == ALVR_CODEC_H264) {
        unsigned char nalType = buf[prefixSize] & 0x1F;
        return nalType == H264_NAL_TYPE_SPS || nalType == H264_NAL_TYPE_AUD;
    }
    if (codec == ALVR_CODEC_HEVC) {
        unsigned char nalType = (buf[prefixSize] >> 1) & 0x3F;
        return nalType == HEVC_NAL_TYPE_VPS || nalType == HEVC_NAL_TYPE_AUD;
    }
    return false;
}

bool HasCompleteConfigHeaders(int codec, const unsigned char* buf, int len) {
    if (!buf || (unsigned)len < sizeof(NAL_PREFIX_4B) + 1) {
        return false;
    }
    const int want = codec == ALVR_CODEC_HEVC ? 3 : 2;
    int offset = 0;
    int8_t prefixSize = getNalPrefixSize(buf);
    if (prefixSize < 0 || prefixSize >= len) {
        return false;
    }
    if (codec == ALVR_CODEC_H264 && (buf[prefixSize] & 0x1F) == H264_NAL_TYPE_AUD) {
        offset = prefixSize + 2;
    } else if (codec == ALVR_CODEC_HEVC && ((buf[prefixSize] >> 1) & 0x3F) == HEVC_NAL_TYPE_AUD) {
        offset = prefixSize + 3;
    }
    int count = 0;
    for (int i = offset; i + (int)sizeof(NAL_PREFIX_4B) <= len;) {
        int8_t p = getNalPrefixSize(buf + i);
        if (p > 0) {
            count++;
            i += p;
        } else {
            i++;
        }
    }
    return count >= want;
}

bool ExtractVideoConfigNals(int codec, unsigned char*& buf, int& len) {
    static bool av1GotFrame = false;

    if ((unsigned)len < sizeof(NAL_PREFIX_4B)) {
        return false;
    }

    if (codec == ALVR_CODEC_H264) {
        return processH264Nals(buf, len);
    } else if (codec == ALVR_CODEC_HEVC) {
        return processHevcNals(buf, len);
    } else if (codec == ALVR_CODEC_AV1 && !av1GotFrame) {
        av1GotFrame = true;
        SetVideoConfigNals(0, 0, codec);
        return true;
    }
    return false;
}

void ParseFrameNals(
    int codec, unsigned char* buf, int len, unsigned long long targetTimestampNs, bool isIdr
) {
    if ((unsigned)len < sizeof(NAL_PREFIX_4B)) {
        return;
    }

    ExtractVideoConfigNals(codec, buf, len);
    VideoSend(targetTimestampNs, buf, len, isIdr);
}
