#ifndef NETSURF_MAIOS_RESOLVE_H
#define NETSURF_MAIOS_RESOLVE_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "maios_display.h"

static struct curl_slist *maios_resolve(nsurl *url, const char *host)
{
    long address;
    __asm__ volatile("syscall" : "=a"(address)
                     : "a"((long)MAIOS_SYS_RESOLVE_IPV4),
                       "D"(host), "S"(strlen(host))
                     : "rcx", "r11", "memory");
    if (address < 0) return NULL;

    lwc_string *port = nsurl_get_component(url, NSURL_PORT);
    lwc_string *scheme = nsurl_get_component(url, NSURL_SCHEME);
    const char *service = port ? lwc_string_data(port) :
                          scheme && !strcmp(lwc_string_data(scheme), "https") ? "443" : "80";
    uint32_t ip = (uint32_t)address;
    char entry[300];
    int length = snprintf(entry, sizeof(entry), "%s:%s:%u.%u.%u.%u",
                          host, service, ip >> 24, (ip >> 16) & 255,
                          (ip >> 8) & 255, ip & 255);
    if (scheme) lwc_string_unref(scheme);
    if (port) lwc_string_unref(port);
    if (length < 0 || (size_t)length >= sizeof(entry)) return NULL;
    return curl_slist_append(NULL, entry);
}

#endif
