#pragma once
/* Stub header: SAOUB uses direct Winsock2 networking, not WZM virtual LAN. */
#include <stdint.h>
#include <stddef.h>
static inline int wzmnet_on(void) { return 0; }
static inline uint32_t wzmnet_vip(void) { return 0; }
static inline int wzmnet_is_vip(uint32_t ip) { (void)ip; return 0; }
static inline int wzmnet_route(uint32_t ip, uint16_t port, uint16_t src_port, const void *buf, size_t len) {
    (void)ip; (void)port; (void)src_port; (void)buf; (void)len; return 0;
}
static inline int wzmnet_map_src(uint32_t *ip, uint16_t *port) { (void)ip; (void)port; return 0; }
