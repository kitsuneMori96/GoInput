// GoInput LAN discovery responder.
//
// Runs a small UDP thread beside the single-threaded TCP agent so an MSI sender can find Go's
// current LAN address with one broadcast instead of scanning or hardcoding an IP. The responder
// is stateless: Discover carries a random 16-byte nonce (frame layout matches protocol/wire.blood),
// Announce returns HMAC-SHA256(token, "goinput-announce-v1" || nonce). The token itself never
// crosses the network and a host without the token cannot forge a valid answer.
//
// Datagram layout (little-endian, one frame per datagram):
//   Discover: header(len=18, kind=9, flags=0, seq=0) + version:u16 + nonce[16]      = 26 bytes
//   Announce: header(len=34, kind=10, flags=0, seq=0) + version:u16 + tag[32]      = 42 bytes

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    GI_DISC_HEADER_BYTES = 8,
    GI_DISC_KIND_DISCOVER = 9,
    GI_DISC_KIND_ANNOUNCE = 10,
    GI_DISC_VERSION = 1,
    GI_DISC_NONCE_BYTES = 16,
    GI_DISC_TAG_BYTES = 32,
    GI_DISC_DISCOVER_PAYLOAD = 2 + GI_DISC_NONCE_BYTES,
    GI_DISC_ANNOUNCE_PAYLOAD = 2 + GI_DISC_TAG_BYTES,
    GI_DISC_TOKEN_MAX = 256,
};

static const char GI_DISC_CONTEXT[] = "goinput-announce-v1";

typedef struct {
    uint16_t port;
    uint32_t token_len;
    int32_t log;
    uint8_t token[GI_DISC_TOKEN_MAX];
} GiDiscCtx;

static uint16_t disc_rd_u16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static void disc_wr_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static int32_t disc_hmac(const GiDiscCtx *ctx, const uint8_t *nonce, uint8_t out[GI_DISC_TAG_BYTES]) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (st >= 0) {
        st = BCryptCreateHash(alg, &hash, NULL, 0, (PUCHAR)ctx->token, ctx->token_len, 0);
    }
    if (st >= 0) {
        st = BCryptHashData(hash, (PUCHAR)GI_DISC_CONTEXT, (ULONG)(sizeof(GI_DISC_CONTEXT) - 1), 0);
    }
    if (st >= 0) {
        st = BCryptHashData(hash, (PUCHAR)nonce, GI_DISC_NONCE_BYTES, 0);
    }
    if (st >= 0) {
        st = BCryptFinishHash(hash, out, GI_DISC_TAG_BYTES, 0);
    }
    if (hash != NULL) {
        BCryptDestroyHash(hash);
    }
    if (alg != NULL) {
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return st >= 0 ? 1 : 0;
}

static DWORD WINAPI disc_thread(LPVOID param) {
    GiDiscCtx *ctx = (GiDiscCtx *)param;
    WSADATA wsa;
    int wsa_ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    SOCKET s = INVALID_SOCKET;
    if (wsa_ok) {
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s != INVALID_SOCKET) {
            struct sockaddr_in me;
            memset(&me, 0, sizeof(me));
            me.sin_family = AF_INET;
            me.sin_addr.s_addr = htonl(INADDR_ANY);
            me.sin_port = htons(ctx->port);
            if (bind(s, (struct sockaddr *)&me, sizeof(me)) != 0) {
                closesocket(s);
                s = INVALID_SOCKET;
            }
        }
    }
    if (s == INVALID_SOCKET) {
        if (ctx->log != 0) {
            fprintf(stderr, "discover: udp responder unavailable on port %u\n", (unsigned)ctx->port);
            fflush(stderr);
        }
        free(ctx);
        if (wsa_ok) {
            WSACleanup();
        }
        return 1;
    }
    if (ctx->log != 0) {
        fprintf(stderr, "discover: listening on udp 0.0.0.0:%u\n", (unsigned)ctx->port);
        fflush(stderr);
    }
    for (;;) {
        uint8_t req[64];
        struct sockaddr_in from;
        int from_len = (int)sizeof(from);
        int n = recvfrom(s, (char *)req, (int)sizeof(req), 0, (struct sockaddr *)&from, &from_len);
        if (n <= 0) {
            continue;
        }
        if (n != (int)(GI_DISC_HEADER_BYTES + GI_DISC_DISCOVER_PAYLOAD)) {
            continue;
        }
        if (disc_rd_u16(req) != GI_DISC_DISCOVER_PAYLOAD || req[2] != GI_DISC_KIND_DISCOVER) {
            continue;
        }
        const uint8_t *payload = req + GI_DISC_HEADER_BYTES;
        if (disc_rd_u16(payload) != GI_DISC_VERSION) {
            continue;
        }
        const uint8_t *nonce = payload + 2;
        uint8_t tag[GI_DISC_TAG_BYTES];
        if (disc_hmac(ctx, nonce, tag) == 0) {
            continue;
        }
        uint8_t out[GI_DISC_HEADER_BYTES + GI_DISC_ANNOUNCE_PAYLOAD];
        disc_wr_u16(out, GI_DISC_ANNOUNCE_PAYLOAD);
        out[2] = GI_DISC_KIND_ANNOUNCE;
        out[3] = 0u;
        out[4] = 0u;
        out[5] = 0u;
        out[6] = 0u;
        out[7] = 0u;
        disc_wr_u16(out + GI_DISC_HEADER_BYTES, GI_DISC_VERSION);
        memcpy(out + GI_DISC_HEADER_BYTES + 2, tag, GI_DISC_TAG_BYTES);
        sendto(s, (const char *)out, (int)sizeof(out), 0, (struct sockaddr *)&from, from_len);
        if (ctx->log != 0) {
            char host[48];
            if (inet_ntop(AF_INET, &from.sin_addr, host, (DWORD)sizeof(host)) != NULL) {
                fprintf(stderr, "discover: answered %s:%u\n", host, (unsigned)ntohs(from.sin_port));
                fflush(stderr);
            }
        }
    }
}

// Start the UDP discovery responder on `port`; `token` is copied, so the caller's buffer may be
// released right after this returns. Returns 1 when the thread was created, 0 otherwise.
int32_t gi_agent_discover_start(uint32_t port, const uint8_t *token, size_t token_len, int32_t log) {
    if (token == NULL || token_len == 0 || token_len > GI_DISC_TOKEN_MAX) {
        return 0;
    }
    GiDiscCtx *ctx = (GiDiscCtx *)calloc(1, sizeof(GiDiscCtx));
    if (ctx == NULL) {
        return 0;
    }
    ctx->port = (uint16_t)port;
    ctx->token_len = (uint32_t)token_len;
    ctx->log = log;
    memcpy(ctx->token, token, token_len);
    HANDLE thread = CreateThread(NULL, 0, disc_thread, ctx, 0, NULL);
    if (thread == NULL) {
        free(ctx);
        return 0;
    }
    CloseHandle(thread);
    return 1;
}
