#pragma once
#include <stddef.h>
#include <string.h>

// Classify only the start of an already rejected response. Return literals;
// never record peer bytes or route the message based on this classification.
static inline const char *uxair_reverse_prefix_shape(const unsigned char *p, size_t n,
                                                     size_t earlier_bytes) {
    if (earlier_bytes) return "prior-fragment";
    if (n >= 5 && !memcmp(p, "HTTP/", 5)) return "http-version-prefix";
    if (n >= 5 && !memcmp(p, "RTSP/", 5)) return "rtsp-version-prefix";
    if (n >= 2 && !memcmp(p, "\r\n", 2)) return "leading-crlf";
    static const char *const methods[] = {"GET ", "POST ", "PUT ", "OPTIONS ", "SET_PARAMETER "};
    for (size_t i = 0; i < sizeof(methods)/sizeof(methods[0]); ++i) {
        const size_t k = strlen(methods[i]);
        if (n >= k && !memcmp(p, methods[i], k)) return "request-method-prefix";
    }
    if(n>=8 && !memcmp(p,"bplist00",8)) return "binary-plist-prefix";
    if(n>=5 && !memcmp(p,"<?xml",5)) return "xml-prefix";
    if(n>=4 && !memcmp(p,"PING",4)) return "ping-prefix";
    if(n>=4 && !memcmp(p,"PONG",4)) return "pong-prefix";
    if(n && p[0]==0) return "leading-zero";
    if(n && p[0]=='\n') return "leading-lf";
    if(n && (p[0]<32 || p[0]>=127)) return "nonprintable-prefix";
    return n < 5 ? "short-unclassified" : "unclassified";
}
