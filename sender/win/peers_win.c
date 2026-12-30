// GoInput sender discovery helper: list reachable Tailscale peer IPv4 addresses.
//
// LAN broadcast discovery only reaches the sender's own L2 segments. Tailscale is a routed
// unicast tunnel (no broadcast), so when the Go agent sits on a different LAN the sender must
// send Discover directly to each tailnet peer's 100.x address instead. Tailscale installs a /32
// route per peer on its own interface; this helper reads those routes so the Blood side can
// unicast Discover to them without shelling out to the CLI.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define GI_TS_MAX_IF 16
#define GI_TS_MAX_OWN 16

static int contains_tailscale(const WCHAR *s) {
    static const WCHAR needle[] = L"tailscale";
    if (s == NULL) {
        return 0;
    }
    for (const WCHAR *p = s; *p != 0; ++p) {
        const WCHAR *a = p;
        const WCHAR *b = needle;
        while (*a != 0 && *b != 0) {
            WCHAR ca = *a;
            WCHAR cb = *b;
            if (ca >= 'A' && ca <= 'Z') {
                ca = (WCHAR)(ca - 'A' + 'a');
            }
            if (cb >= 'A' && cb <= 'Z') {
                cb = (WCHAR)(cb - 'A' + 'a');
            }
            if (ca != cb) {
                break;
            }
            ++a;
            ++b;
        }
        if (*b == 0) {
            return 1;
        }
    }
    return 0;
}

static uint32_t ipv4_host_bits(const struct in_addr *addr) {
    const uint8_t *b = (const uint8_t *)&addr->S_un.S_addr;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

// Write up to `cap` tailnet peer IPv4 addresses (host-order bits, first octet in the high byte)
// into `out`; returns how many were written. Returns 0 when Tailscale is absent or has no peers.
int32_t gi_sender_tailscale_peers(uint32_t *out, int32_t cap) {
    if (out == NULL || cap <= 0) {
        return 0;
    }

    ULONG size = 0;
    (void)GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, NULL, &size);
    if (size == 0) {
        return 0;
    }
    PIP_ADAPTER_ADDRESSES addrs = (PIP_ADAPTER_ADDRESSES)malloc(size);
    if (addrs == NULL) {
        return 0;
    }
    ULONG rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, addrs, &size);
    if (rc != NO_ERROR) {
        free(addrs);
        return 0;
    }

    ULONG ts_if[GI_TS_MAX_IF];
    int ts_if_n = 0;
    uint32_t own[GI_TS_MAX_OWN];
    int own_n = 0;
    for (PIP_ADAPTER_ADDRESSES a = addrs; a != NULL; a = a->Next) {
        if (!contains_tailscale(a->FriendlyName) && !contains_tailscale(a->Description)) {
            continue;
        }
        if (ts_if_n < GI_TS_MAX_IF) {
            ts_if[ts_if_n++] = a->IfIndex;
        }
        for (PIP_ADAPTER_UNICAST_ADDRESS u = a->FirstUnicastAddress; u != NULL; u = u->Next) {
            if (u->Address.lpSockaddr == NULL || u->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            const struct sockaddr_in *sin = (const struct sockaddr_in *)u->Address.lpSockaddr;
            if (own_n < GI_TS_MAX_OWN) {
                own[own_n++] = ipv4_host_bits(&sin->sin_addr);
            }
        }
    }
    free(addrs);
    if (ts_if_n == 0) {
        return 0;
    }

    PMIB_IPFORWARD_TABLE2 table = NULL;
    if (GetIpForwardTable2(AF_INET, &table) != NO_ERROR || table == NULL) {
        return 0;
    }
    int32_t count = 0;
    for (ULONG i = 0; i < table->NumEntries && count < cap; ++i) {
        const MIB_IPFORWARD_ROW2 *row = &table->Table[i];
        if (row->DestinationPrefix.PrefixLength != 32) {
            continue;
        }
        int on_ts = 0;
        for (int k = 0; k < ts_if_n; ++k) {
            if (ts_if[k] == row->InterfaceIndex) {
                on_ts = 1;
                break;
            }
        }
        if (!on_ts) {
            continue;
        }
        const struct sockaddr_in *sin = (const struct sockaddr_in *)&row->DestinationPrefix.Prefix;
        uint32_t bits = ipv4_host_bits(&sin->sin_addr);
        // Skip the MagicDNS/control endpoint and this machine's own tailnet address.
        if (bits == 0x64646464u || (bits >> 24u) == 0u || bits == 0xFFFFFFFFu) {
            continue;
        }
        int skip = 0;
        for (int k = 0; k < own_n; ++k) {
            if (own[k] == bits) {
                skip = 1;
                break;
            }
        }
        for (int32_t k = 0; k < count && !skip; ++k) {
            if (out[k] == bits) {
                skip = 1;
            }
        }
        if (!skip) {
            out[count++] = bits;
        }
    }
    FreeMibTable(table);
    return count;
}
