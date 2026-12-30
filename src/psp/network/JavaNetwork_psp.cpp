#include "java/JavaNetwork.h"

#ifdef PSP_PLATFORM

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <pspnet.h>
#include <pspnet_apctl.h>
#include <pspnet_inet.h>
#include <pspnet_resolver.h>
#include <pspthreadman.h>
#include <psputility.h>
#include <psputility_netmodules.h>
#include <psputility_netconf.h>
#include <psputility_sysparam.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include "platform/RenderAPI.h"

#include "platform/Mutex.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <cstring>
#include <istream>
#include <ostream>
#include <streambuf>
#include <string>
#include <utility>
#include <vector>

namespace
{
PlatformMutex s_netInitMutex;
PlatformMutex s_dnsMutex;
std::vector<std::pair<std::string, std::uint32_t>> s_dnsCache;
bool s_netModulesReady = false;
bool s_netReady = false;
bool s_netFailed = false;
std::string s_lastNetError;

void pspNetTrace(const char * /*stage*/, const char * /*detail*/ = nullptr, int /*code*/ = 0)
{
    // Light logging mode: verbose per-step traces disabled to avoid disk I/O
    // during normal online gameplay. Real errors still log via recordNetError(),
    // [thr_fail], and [netErr site=...].
}

void recordNetError(const char *stage, int code)
{
    char buf[96];
    std::snprintf(buf, sizeof(buf), "Wi-Fi [%s]: 0x%08X", stage, static_cast<unsigned int>(code));
    s_lastNetError = buf;
    FILE *f = std::fopen("wifi_diag.txt", "a");
    if (f)
    {
        std::fprintf(f, "[tid=%d] %s\n", sceKernelGetThreadId(), buf);
        std::fflush(f);
        std::fclose(f);
    }
}

bool ensurePspNetModules()
{
    if (s_netModulesReady)
        return true;

    s_lastNetError.clear();
    const int modCommon = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
    if (modCommon < 0 &&
        modCommon != static_cast<int>(0x80110802) &&
        modCommon != static_cast<int>(0x80111101))
    {
        recordNetError("modCommon", modCommon);
        return false;
    }
    const int modInet = sceUtilityLoadNetModule(PSP_NET_MODULE_INET);
    if (modInet < 0 &&
        modInet != static_cast<int>(0x80110802) &&
        modInet != static_cast<int>(0x80111101))
    {
        recordNetError("modInet", modInet);
        return false;
    }

    static const int kNetPoolSizes[] = { 128 * 1024, 64 * 1024, 32 * 1024 };
    int ret = -1;
    for (int poolBytes : kNetPoolSizes)
    {
        ret = sceNetInit(poolBytes, 42, 4 * 1024, 42, 4 * 1024);
        if (ret >= 0 || ret == static_cast<int>(0x80410101))
            break;
    }
    if (ret < 0 && ret != static_cast<int>(0x80410101))
    {
        recordNetError("sceNetInit", ret);
        return false;
    }
    ret = sceNetInetInit();
    if (ret < 0 && ret != static_cast<int>(0x80410201))
    {
        recordNetError("sceNetInetInit", ret);
        return false;
    }
    // Skip sceNetResolverInit() because we use direct UDP DNS (and avoid
    // unused sceNetResolver stub ordering issues in psp-fixup-imports).
    ret = sceNetApctlInit(0x2000, 48);
    if (ret < 0 && ret != static_cast<int>(0x80410a01))
    {
        recordNetError("sceNetApctlInit", ret);
        return false;
    }

    s_netFailed = false;
    s_netModulesReady = true;
    return true;
}

bool ensurePspNetwork()
{
    int state = 0;
    {
        std::lock_guard<PlatformMutex> lock(s_netInitMutex);
        if (!ensurePspNetModules())
        {
            pspNetTrace("modules_fail");
            return false;
        }

        if (sceNetApctlGetState(&state) < 0)
        {
            pspNetTrace("apctl_get_fail");
            return false;
        }

        pspNetTrace("apctl_init_state", nullptr, state);

        // Never block the UI for 8 s retrying a missing profile #1 on real PSP;
        // return immediately if already connected via XMB Wi-Fi Config.
        if (state == PSP_NET_APCTL_STATE_GOT_IP)
        {
            s_lastNetError.clear();
            s_netReady = true;
            return true;
        }

        if (state == PSP_NET_APCTL_STATE_DISCONNECTED)
        {
            const int connRet = sceNetApctlConnect(1);
            pspNetTrace("apctlConnect(1)", nullptr, connRet);
            if (connRet < 0)
            {
                recordNetError("apctlConnect", connRet);
                return false;
            }
        }
    }

    // Bounded 15-second wait for real-PSP AP association + DHCP (outside s_netInitMutex
    // so ping and connect threads never deadlock or stall each other).
    for (int i = 0; i < 150; ++i)
    {
        if (sceNetApctlGetState(&state) < 0)
        {
            pspNetTrace("apctl_wait_get_fail", nullptr, i);
            return false;
        }
        if (state == PSP_NET_APCTL_STATE_GOT_IP)
            break;
        sceKernelDelayThread(100 * 1000);
    }
    pspNetTrace("apctl_wait_end", nullptr, state);
    if (state != PSP_NET_APCTL_STATE_GOT_IP)
    {
        recordNetError("apctlWait", state);
        return false;
    }

    s_lastNetError.clear();
    s_netReady = true;
    return true;
}

bool resolveHostUdpDns(const std::string &host, const char *dnsIp, struct in_addr &outAddr)
{
    if (!dnsIp || dnsIp[0] == '\0')
        return false;

    struct in_addr dnsAddr{};
    if (inet_aton(dnsIp, &dnsAddr) == 0 || dnsAddr.s_addr == 0)
        return false;

    std::uint8_t pkt[512];
    std::memset(pkt, 0, sizeof(pkt));
    static std::atomic<std::uint16_t> s_txId{0x1234};
    const std::uint16_t txId = ++s_txId;
    pkt[0] = static_cast<std::uint8_t>((txId >> 8) & 0xFF);
    pkt[1] = static_cast<std::uint8_t>(txId & 0xFF);
    pkt[2] = 0x01; // RD = 1 (recursion desired)
    pkt[5] = 0x01; // QDCOUNT = 1

    std::size_t off = 12;
    std::size_t pos = 0;
    while (pos < host.size())
    {
        std::size_t dot = host.find('.', pos);
        if (dot == std::string::npos)
            dot = host.size();
        const std::size_t labelLen = dot - pos;
        if (labelLen == 0 || labelLen > 63 || off + 1 + labelLen + 5 >= sizeof(pkt))
            return false;
        pkt[off++] = static_cast<std::uint8_t>(labelLen);
        std::memcpy(pkt + off, host.data() + pos, labelLen);
        off += labelLen;
        pos = (dot < host.size()) ? (dot + 1) : host.size();
    }
    pkt[off++] = 0x00; // root label
    pkt[off++] = 0x00;
    pkt[off++] = 0x01; // QTYPE = A
    pkt[off++] = 0x00;
    pkt[off++] = 0x01; // QCLASS = IN

    const int fd = sceNetInetSocket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
    {
        pspNetTrace("dns_udp_sock_fail", dnsIp, fd);
        return false;
    }

    // Bind ephemeral local UDP port before sendto(): some real PSP firmware
    // revisions drop replies to unbound SOCK_DGRAM sockets.
    struct sockaddr_in local{};
    local.sin_len = sizeof(local);
    local.sin_family = AF_INET;
    local.sin_port = 0;
    local.sin_addr.s_addr = INADDR_ANY;
    const int bindRc = sceNetInetBind(fd, reinterpret_cast<const struct sockaddr *>(&local), sizeof(local));
    pspNetTrace("dns_udp_bind_rc", dnsIp, bindRc < 0 ? sceNetInetGetErrno() : bindRc);

    // Non-blocking UDP socket + strict 2.0 s wall-clock polling loop:
    // immune to real-PSP firmware ignoring SO_RCVTIMEO and to fd_set quirks.
    int nonBlock = 1;
    const int nbRc = sceNetInetSetsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &nonBlock, sizeof(nonBlock));
    pspNetTrace("dns_udp_nb_rc", dnsIp, nbRc);

    struct sockaddr_in sin{};
    sin.sin_len = sizeof(sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons(53);
    sin.sin_addr = dnsAddr;

    const int sent = static_cast<int>(sceNetInetSendto(
        fd, pkt, off, 0, reinterpret_cast<const struct sockaddr *>(&sin), sizeof(sin)));
    pspNetTrace("dns_udp_sent", dnsIp, sent < 0 ? sceNetInetGetErrno() : sent);
    if (sent != static_cast<int>(off))
    {
        sceNetInetClose(fd);
        return false;
    }

    std::uint8_t resp[512];
    struct sockaddr_in from{};
    socklen_t fromLen = sizeof(from);
    int got = -1;
    int lastErr = 0;
    const unsigned int tStartMs = sceKernelGetSystemTimeLow() / 1000u;
    for (int tries = 0; tries < 100; ++tries)
    {
        fromLen = sizeof(from);
        got = static_cast<int>(sceNetInetRecvfrom(
            fd, resp, sizeof(resp), 0, reinterpret_cast<struct sockaddr *>(&from), &fromLen));
        if (got >= 0)
            break;
        lastErr = sceNetInetGetErrno();
        if (lastErr != EAGAIN && lastErr != EWOULDBLOCK && lastErr != 11 && lastErr != 35 && lastErr != 119)
            break;
        if ((sceKernelGetSystemTimeLow() / 1000u) - tStartMs >= 2000u)
            break;
        sceKernelDelayThread(20 * 1000);
    }
    sceNetInetClose(fd);

    if (got < 0)
    {
        pspNetTrace("dns_udp_timeout", dnsIp, lastErr);
        return false;
    }
    if (got < 12)
    {
        pspNetTrace("dns_udp_short", dnsIp, got);
        return false;
    }
    pspNetTrace("dns_udp_got", dnsIp, got);

    const std::uint16_t respId = static_cast<std::uint16_t>((resp[0] << 8) | resp[1]);
    if (respId != txId)
        return false;

    const std::uint16_t qdCount = static_cast<std::uint16_t>((resp[4] << 8) | resp[5]);
    const std::uint16_t anCount = static_cast<std::uint16_t>((resp[6] << 8) | resp[7]);
    std::size_t rOff = 12;

    // Skip question section
    for (std::uint16_t q = 0; q < qdCount; ++q)
    {
        while (rOff < static_cast<std::size_t>(got))
        {
            const std::uint8_t len = resp[rOff];
            if (len == 0)
            {
                ++rOff;
                break;
            }
            if ((len & 0xC0) == 0xC0)
            {
                rOff += 2;
                break;
            }
            rOff += 1 + len;
        }
        rOff += 4; // QTYPE + QCLASS
        if (rOff > static_cast<std::size_t>(got))
            return false;
    }

    // Parse answers for first A record (TYPE=1, CLASS=1, RDLENGTH=4)
    for (std::uint16_t a = 0; a < anCount && rOff < static_cast<std::size_t>(got); ++a)
    {
        while (rOff < static_cast<std::size_t>(got))
        {
            const std::uint8_t len = resp[rOff];
            if (len == 0)
            {
                ++rOff;
                break;
            }
            if ((len & 0xC0) == 0xC0)
            {
                rOff += 2;
                break;
            }
            rOff += 1 + len;
        }
        if (rOff + 10 > static_cast<std::size_t>(got))
            return false;

        const std::uint16_t rrType = static_cast<std::uint16_t>((resp[rOff] << 8) | resp[rOff + 1]);
        const std::uint16_t rrClass = static_cast<std::uint16_t>((resp[rOff + 2] << 8) | resp[rOff + 3]);
        const std::uint16_t rdLen = static_cast<std::uint16_t>((resp[rOff + 8] << 8) | resp[rOff + 9]);
        rOff += 10;
        if (rOff + rdLen > static_cast<std::size_t>(got))
            return false;

        if (rrType == 1 && rrClass == 1 && rdLen == 4)
        {
            std::memcpy(&outAddr.s_addr, resp + rOff, 4);
            pspNetTrace("dns_udp_ok", dnsIp, static_cast<int>(outAddr.s_addr));
            return true;
        }
        rOff += rdLen;
    }

    pspNetTrace("dns_udp_no_a", dnsIp, anCount);
    return false;
}

bool resolveHost(const std::string &host, struct in_addr &outAddr)
{
    if (host.empty())
        return false;

    pspNetTrace("resolve_start", host.c_str(), 0);

    // Fast path 1: dotted-quad IPv4 addresses (LAN / PS2 crossplay).
    if (inet_aton(host.c_str(), &outAddr) != 0)
    {
        pspNetTrace("resolve_ip", host.c_str(), static_cast<int>(outAddr.s_addr));
        return true;
    }

    // Fast path 2: in-memory DNS cache (avoids repeated lookups on ping + connect).
    {
        std::lock_guard<PlatformMutex> lock(s_dnsMutex);
        for (const auto &entry : s_dnsCache)
        {
            if (entry.first == host)
            {
                outAddr.s_addr = entry.second;
                pspNetTrace("dns_cache_hit", host.c_str(), static_cast<int>(outAddr.s_addr));
                return true;
            }
        }
    }

    // Primary path: direct non-blocking UDP DNS query (immune to real-PSP
    // sceNetResolverStartNtoA hangs). Try router DNS first, then 8.8.8.8 / 1.1.1.1.
    bool resolved = false;
    union SceNetApctlInfo netInfo;
    std::memset(&netInfo, 0, sizeof(netInfo));
    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &netInfo) >= 0 && netInfo.ip[0] != '\0')
        pspNetTrace("apctl_ip", netInfo.ip, 0);
    std::memset(&netInfo, 0, sizeof(netInfo));
    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_GATEWAY, &netInfo) >= 0 && netInfo.gateway[0] != '\0')
        pspNetTrace("apctl_gw", netInfo.gateway, 0);
    std::memset(&netInfo, 0, sizeof(netInfo));
    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_SUBNETMASK, &netInfo) >= 0 && netInfo.subNetMask[0] != '\0')
        pspNetTrace("apctl_mask", netInfo.subNetMask, 0);
    std::memset(&netInfo, 0, sizeof(netInfo));
    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_SSID, &netInfo) >= 0 && netInfo.ssid[0] != '\0')
        pspNetTrace("apctl_ssid", reinterpret_cast<const char *>(netInfo.ssid), 0);

    union SceNetApctlInfo dnsInfo;
    std::memset(&dnsInfo, 0, sizeof(dnsInfo));
    if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_PRIMDNS, &dnsInfo) >= 0 && dnsInfo.primaryDns[0] != '\0')
    {
        pspNetTrace("dns_udp_try", dnsInfo.primaryDns, 0);
        resolved = resolveHostUdpDns(host, dnsInfo.primaryDns, outAddr);
    }
    if (!resolved)
    {
        pspNetTrace("dns_udp_try", "8.8.8.8", 0);
        resolved = resolveHostUdpDns(host, "8.8.8.8", outAddr);
    }
    if (!resolved)
    {
        pspNetTrace("dns_udp_try", "1.1.1.1", 0);
        resolved = resolveHostUdpDns(host, "1.1.1.1", outAddr);
    }

    // Do NOT fall back to sceNetResolverStartNtoA(): on real PSP firmware it
    // hangs indefinitely and deadlocks Quit Game / concurrent network threads.
    if (!resolved)
    {
        pspNetTrace("dns_all_failed", host.c_str(), 0);
        recordNetError("dnsTimeout", 0);
    }

    if (resolved)
    {
        std::lock_guard<PlatformMutex> lock(s_dnsMutex);
        for (auto &entry : s_dnsCache)
        {
            if (entry.first == host)
            {
                entry.second = outAddr.s_addr;
                return true;
            }
        }
        if (s_dnsCache.size() >= 16)
            s_dnsCache.erase(s_dnsCache.begin());
        const std::uint32_t ipVal = outAddr.s_addr;
        s_dnsCache.emplace_back(host, ipVal);
    }
    return resolved;
}

void applyRecvTimeout(int fd, int timeoutMs)
{
    if (fd < 0)
        return;
    // PSP expects 32-bit tv_sec/tv_usec (not newlib's 64-bit time_t struct timeval).
    struct SceNetInetTimeval tv{};
    if (timeoutMs > 0)
    {
        tv.tv_sec = static_cast<std::uint32_t>(timeoutMs / 1000);
        tv.tv_usec = static_cast<std::uint32_t>((timeoutMs % 1000) * 1000);
    }
    sceNetInetSetsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

class PspSocket final : public JavaNetwork::Socket
{
public:
    ~PspSocket() override { close(); }

    bool connect(const std::string &host, int port) override
    {
        close();
        pspNetTrace("tcp_start", host.c_str(), port);
        if (!ensurePspNetwork())
        {
            pspNetTrace("tcp_net_fail", host.c_str(), port);
            return false;
        }

        struct in_addr addr{};
        if (!resolveHost(host, addr))
        {
            pspNetTrace("tcp_resolve_fail", host.c_str(), port);
            return false;
        }

        const int fd = sceNetInetSocket(AF_INET, SOCK_STREAM, 0);
        pspNetTrace("tcp_sock", host.c_str(), fd);
        if (fd < 0)
            return false;

        int noDelay = 1;
        sceNetInetSetsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay));

        // Bound TCP connect/send/recv on real PSP Wi-Fi so a dropped packet
        // never hangs forever on "Connecting to the server...".
        struct SceNetInetTimeval connTv{};
        connTv.tv_sec = 5;
        connTv.tv_usec = 0;
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &connTv, sizeof(connTv));
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &connTv, sizeof(connTv));

        struct sockaddr_in sin{};
        sin.sin_len = sizeof(sin);
        sin.sin_family = AF_INET;
        sin.sin_port = htons(static_cast<uint16_t>(port));
        sin.sin_addr = addr;

        // Non-blocking connect with real 5-second sceNetInetSelect() timeout
        // (real PSP firmware often ignores SO_SNDTIMEO on blocking connect()).
        int nonBlock = 1;
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &nonBlock, sizeof(nonBlock));

        const int connRc = sceNetInetConnect(fd, reinterpret_cast<const struct sockaddr *>(&sin), sizeof(sin));
        pspNetTrace("tcp_connect_rc", host.c_str(), connRc);
        if (connRc < 0)
        {
            const int err = sceNetInetGetErrno();
            pspNetTrace("tcp_connect_errno", host.c_str(), err);
            if (err != EINPROGRESS && err != 119 && err != 36)
            {
                recordNetError("inetConnect", err);
                sceNetInetClose(fd);
                return false;
            }
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct SceNetInetTimeval selTv{};
            selTv.tv_sec = 5;
            selTv.tv_usec = 0;
            const int selRc = sceNetInetSelect(fd + 1, nullptr, &wfds, nullptr, &selTv);
            pspNetTrace("tcp_select_rc", host.c_str(), selRc);
            if (selRc <= 0)
            {
                recordNetError("inetTimeout", selRc == 0 ? 0 : sceNetInetGetErrno());
                sceNetInetClose(fd);
                return false;
            }
            int soErr = 0;
            socklen_t soLen = sizeof(soErr);
            const int gsRc = sceNetInetGetsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &soLen);
            pspNetTrace("tcp_so_err", host.c_str(), gsRc < 0 ? gsRc : soErr);
            if (gsRc < 0 || soErr != 0)
            {
                recordNetError("inetSoErr", soErr);
                sceNetInetClose(fd);
                return false;
            }
        }

        nonBlock = 0;
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &nonBlock, sizeof(nonBlock));

        // Give live gameplay/login traffic generous timeouts (connect() used 5 s).
        struct SceNetInetTimeval ioTv{};
        ioTv.tv_sec = 30;
        ioTv.tv_usec = 0;
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &ioTv, sizeof(ioTv));
        ioTv.tv_sec = 15;
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &ioTv, sizeof(ioTv));

        fd_ = fd;
        remoteAddress_ = host + ":" + std::to_string(port);
        if (timeoutMs_ > 0)
            applyRecvTimeout(fd_, timeoutMs_);
        pspNetTrace("tcp_connected", remoteAddress_.c_str(), fd);
        return true;
    }

    int read(char *buffer, int length) override
    {
        const int fd = fd_.load(std::memory_order_acquire);
        if (fd < 0 || !buffer || length <= 0)
            return -1;
        const size_t got = sceNetInetRecv(fd, buffer, static_cast<size_t>(length), 0);
        const auto signedGot = static_cast<ssize_t>(got);
        if (signedGot > 0)
            receivedBytes_ += static_cast<std::size_t>(signedGot);
        else
            pspNetTrace("tcp_recv_end", remoteAddress_.c_str(), signedGot == 0 ? 0 : sceNetInetGetErrno());
        return static_cast<int>(signedGot);
    }

    bool write(const char *buffer, int length) override
    {
        const int fd = fd_.load(std::memory_order_acquire);
        if (fd < 0 || (!buffer && length > 0))
            return false;
        int sentTotal = 0;
        while (sentTotal < length)
        {
            const size_t sent = sceNetInetSend(fd, buffer + sentTotal, static_cast<size_t>(length - sentTotal), 0);
            const auto signedSent = static_cast<ssize_t>(sent);
            if (signedSent <= 0)
            {
                pspNetTrace("tcp_send_err", remoteAddress_.c_str(), signedSent == 0 ? 0 : sceNetInetGetErrno());
                return false;
            }
            sentTotal += static_cast<int>(signedSent);
            sentBytes_ += static_cast<std::size_t>(signedSent);
        }
        return true;
    }

    bool flush() override { return fd_.load(std::memory_order_acquire) >= 0; }

    void interruptRead() override
    {
        const int fd = fd_.load(std::memory_order_acquire);
        if (fd >= 0)
            sceNetInetShutdown(fd, SHUT_RD);
    }

    void setReadTimeout(int timeoutMs) override
    {
        timeoutMs_ = timeoutMs;
        const int fd = fd_.load(std::memory_order_acquire);
        if (fd >= 0)
            applyRecvTimeout(fd, timeoutMs_);
    }

    void close() override
    {
        const int fd = fd_.exchange(-1, std::memory_order_acq_rel);
        if (fd >= 0)
        {
            sceNetInetShutdown(fd, SHUT_RDWR);
            sceNetInetClose(fd);
        }
    }

    std::string getRemoteSocketAddress() const override { return remoteAddress_; }
    std::size_t getReceivedByteCount() const override { return receivedBytes_; }
    std::size_t getSentByteCount() const override { return sentBytes_; }

private:
    std::atomic<int> fd_{-1};
    int timeoutMs_ = 0;
    std::string remoteAddress_;
    std::size_t receivedBytes_ = 0;
    std::size_t sentBytes_ = 0;
};

class PspUdpSocket final : public JavaNetwork::UdpSocket
{
public:
    ~PspUdpSocket() override { close(); }

    bool connect(const std::string &host, int port) override
    {
        close();
        if (!ensurePspNetwork())
            return false;

        struct in_addr addr{};
        if (!resolveHost(host, addr))
            return false;

        const int fd = sceNetInetSocket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0)
            return false;

        struct sockaddr_in sin{};
        sin.sin_len = sizeof(sin);
        sin.sin_family = AF_INET;
        sin.sin_port = htons(static_cast<uint16_t>(port));
        sin.sin_addr = addr;

        // Non-blocking connect with real 5-second sceNetInetSelect() timeout
        // (real PSP firmware often ignores SO_SNDTIMEO on blocking connect()).
        int nonBlock = 1;
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &nonBlock, sizeof(nonBlock));

        const int connRc = sceNetInetConnect(fd, reinterpret_cast<const struct sockaddr *>(&sin), sizeof(sin));
        if (connRc < 0)
        {
            const int err = sceNetInetGetErrno();
            if (err != EINPROGRESS && err != 119 && err != 36)
            {
                recordNetError("inetConnect", err);
                sceNetInetClose(fd);
                return false;
            }
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct SceNetInetTimeval selTv{};
            selTv.tv_sec = 5;
            selTv.tv_usec = 0;
            const int selRc = sceNetInetSelect(fd + 1, nullptr, &wfds, nullptr, &selTv);
            if (selRc <= 0)
            {
                recordNetError("inetTimeout", selRc == 0 ? 0 : sceNetInetGetErrno());
                sceNetInetClose(fd);
                return false;
            }
            int soErr = 0;
            socklen_t soLen = sizeof(soErr);
            if (sceNetInetGetsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &soLen) < 0 || soErr != 0)
            {
                recordNetError("inetSoErr", soErr);
                sceNetInetClose(fd);
                return false;
            }
        }

        nonBlock = 0;
        sceNetInetSetsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &nonBlock, sizeof(nonBlock));

        fd_ = fd;
        if (timeoutMs_ > 0)
            applyRecvTimeout(fd_, timeoutMs_);
        return true;
    }

    int recvPacket(void *buffer, int maxLength) override
    {
        if (fd_ < 0 || !buffer || maxLength <= 0)
            return -1;
        const size_t got = sceNetInetRecv(fd_, buffer, static_cast<size_t>(maxLength), 0);
        const auto signedGot = static_cast<ssize_t>(got);
        if (signedGot < 0)
            return 0; // Treat timeout / transient recv error cleanly as 0-byte timeout.
        return static_cast<int>(signedGot);
    }

    bool sendPacket(const void *data, int length) override
    {
        if (fd_ < 0 || !data || length <= 0)
            return false;
        const size_t sent = sceNetInetSend(fd_, data, static_cast<size_t>(length), 0);
        return static_cast<ssize_t>(sent) == length;
    }

    void setReadTimeout(int timeoutMs) override
    {
        timeoutMs_ = timeoutMs;
        if (fd_ >= 0)
            applyRecvTimeout(fd_, timeoutMs_);
    }

    void close() override
    {
        if (fd_ >= 0)
        {
            sceNetInetClose(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_ = -1;
    int timeoutMs_ = 0;
};

class PspSocketInBuf final : public std::streambuf
{
public:
    explicit PspSocketInBuf(JavaNetwork::Socket &socket) : socket_(socket), buf_(2048)
    {
        setg(buf_.data(), buf_.data(), buf_.data());
    }

protected:
    int_type underflow() override
    {
        if (gptr() < egptr())
            return traits_type::to_int_type(*gptr());
        const int n = socket_.read(buf_.data(), static_cast<int>(buf_.size()));
        if (n <= 0)
            return traits_type::eof();
        setg(buf_.data(), buf_.data(), buf_.data() + n);
        return traits_type::to_int_type(*gptr());
    }

private:
    JavaNetwork::Socket &socket_;
    std::vector<char> buf_;
};

class PspSocketOutBuf final : public std::streambuf
{
public:
    explicit PspSocketOutBuf(JavaNetwork::Socket &socket) : socket_(socket), buf_(2048)
    {
        setp(buf_.data(), buf_.data() + buf_.size());
    }

    ~PspSocketOutBuf() override { sync(); }

protected:
    int_type overflow(int_type ch) override
    {
        if (sync() != 0)
            return traits_type::eof();
        if (!traits_type::eq_int_type(ch, traits_type::eof()))
        {
            *pptr() = traits_type::to_char_type(ch);
            pbump(1);
        }
        return ch;
    }

    int sync() override
    {
        const std::ptrdiff_t pending = pptr() - pbase();
        if (pending <= 0)
            return 0;
        const bool ok = socket_.write(pbase(), static_cast<int>(pending));
        setp(buf_.data(), buf_.data() + buf_.size());
        return ok ? 0 : -1;
    }

private:
    JavaNetwork::Socket &socket_;
    std::vector<char> buf_;
};

class PspSocketIStream final : public std::istream
{
public:
    explicit PspSocketIStream(JavaNetwork::Socket &socket) : std::istream(nullptr), buf_(socket)
    {
        rdbuf(&buf_);
    }

private:
    PspSocketInBuf buf_;
};

class PspSocketOStream final : public std::ostream
{
public:
    explicit PspSocketOStream(JavaNetwork::Socket &socket) : std::ostream(nullptr), buf_(socket)
    {
        rdbuf(&buf_);
    }

private:
    PspSocketOutBuf buf_;
};
} // namespace

namespace JavaNetwork
{

bool readUrl(const std::string &, std::vector<unsigned char> &)
{
    return false;
}

int getResponseCode(const std::string &)
{
    return 404;
}

bool postUrl(const std::string &, const std::string &,
             const std::string &, std::vector<unsigned char> &)
{
    return false;
}

std::string getPspLastNetError()
{
    return s_lastNetError;
}

bool openPspNetconfDialog()
{
    s_lastNetError.clear();
    if (!ensurePspNetModules())
        return false;

    void *geList = renderPspSuspendGuForDialog();
    if (geList == nullptr)
    {
        recordNetError("suspendGu", -1);
        return false;
    }

    struct pspUtilityNetconfAdhoc adhocparam;
    std::memset(&adhocparam, 0, sizeof(adhocparam));
    pspUtilityNetconfData data;
    std::memset(&data, 0, sizeof(data));
    data.base.size = sizeof(data);
    data.adhocparam = &adhocparam;
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &data.base.language);
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_UNKNOWN, &data.base.buttonSwap);
    data.base.graphicsThread = 0x11;
    data.base.accessThread = 0x13;
    data.base.fontThread = 0x12;
    data.base.soundThread = 0x10;
    data.action = PSP_NETCONF_ACTION_CONNECTAP;
    data.hotspot = 0;
    data.wifisp = 0;

    const int initRet = sceUtilityNetconfInitStart(&data);
    if (initRet < 0)
    {
        recordNetError("initStart", initRet);
        renderPspResumeGuAfterDialog();
        return false;
    }

    bool done = false;
    bool shutdownStarted = false;
    while (!done)
    {
        sceGuStart(GU_DIRECT, geList);
        sceGuClearColor(0xFF101010u);
        sceGuClear(GU_COLOR_BUFFER_BIT);
        sceGuFinish();
        sceGuSync(0, 0);

        const int status = sceUtilityNetconfGetStatus();
        switch (status)
        {
        case PSP_UTILITY_DIALOG_VISIBLE:
            sceUtilityNetconfUpdate(1);
            break;
        case PSP_UTILITY_DIALOG_QUIT:
            if (!shutdownStarted)
            {
                sceUtilityNetconfShutdownStart();
                shutdownStarted = true;
            }
            break;
        case PSP_UTILITY_DIALOG_FINISHED:
            if (!shutdownStarted)
            {
                sceUtilityNetconfShutdownStart();
                shutdownStarted = true;
            }
            break;
        case PSP_UTILITY_DIALOG_NONE:
            done = true;
            break;
        default:
            break;
        }

        sceDisplayWaitVblankStart();
        sceGuSwapBuffers();
    }

    renderPspResumeGuAfterDialog();

    if (data.base.result < 0)
        recordNetError("result", data.base.result);

    int state = 0;
    if (sceNetApctlGetState(&state) >= 0 && state == PSP_NET_APCTL_STATE_GOT_IP)
    {
        s_netReady = true;
        return true;
    }
    if (s_lastNetError.empty())
        recordNetError("apctlState", state);
    return false;
}

std::unique_ptr<Socket> createSocket()
{
    return std::make_unique<PspSocket>();
}

std::unique_ptr<UdpSocket> createUdpSocket()
{
    return std::make_unique<PspUdpSocket>();
}

std::unique_ptr<std::istream> createInputStream(Socket &socket)
{
    return std::make_unique<PspSocketIStream>(socket);
}

std::unique_ptr<std::ostream> createOutputStream(Socket &socket)
{
    return std::make_unique<PspSocketOStream>(socket);
}

} // namespace JavaNetwork

#endif // PSP_PLATFORM
