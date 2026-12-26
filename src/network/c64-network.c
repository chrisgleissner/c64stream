/*
C64 Stream - An OBS Studio source plugin for Commodore 64 video and audio streaming
Copyright (C) 2025 Christian Gleissner

Licensed under the GNU General Public License v2.0 or later.
See <https://www.gnu.org/licenses/> for details.
*/
#include <obs-module.h>
#include <util/platform.h>
#include <string.h>
#include "c64-logging.h"
#include "c64-network.h"
#include "plugin-support.h"

#ifndef _WIN32
#include <poll.h>
#endif

// Additional includes for enhanced hostname resolution
#if !defined(_WIN32)
#include <resolv.h>
#include <arpa/nameser.h>
#endif

// Enhanced DNS resolution functions (Linux/macOS)
#if !defined(_WIN32)
/**
 * Direct DNS query to a specific DNS server (like dig @192.168.1.1)
 * This bypasses systemd-resolved and queries the router/DNS server directly
 */
static bool resolve_hostname_direct_dns(const char *hostname, const char *dns_server, char *ip_buffer,
                                        size_t buffer_size)
{
    if (!hostname || !dns_server || !ip_buffer || buffer_size < 16) {
        return false;
    }

    struct __res_state res;
    unsigned char answer[NS_PACKETSZ];
    ns_msg msg;
    ns_rr rr;

    C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Direct DNS query to %s for hostname: %s", dns_server, hostname);

    // Initialize resolver
    if (res_ninit(&res) != 0) {
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " res_ninit failed for DNS server %s", dns_server);
        return false;
    }

    // IMPORTANT: bound the resolver so it cannot block indefinitely.
    // On some macOS versions, resolver calls from the UI thread can appear to hang.
    // Even in a background thread we want a hard upper bound.
    //
    // retrans: per-try timeout in seconds
    // retry: number of retries
    res.retrans = 1;
    res.retry = 1;

    // Set custom DNS server
    struct sockaddr_in dns_addr;
    memset(&dns_addr, 0, sizeof(dns_addr));
    dns_addr.sin_family = AF_INET;
    dns_addr.sin_port = htons(53);

    if (inet_aton(dns_server, &dns_addr.sin_addr) == 0) {
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Invalid DNS server IP: %s", dns_server);
        res_nclose(&res);
        return false;
    }

    // Clear existing DNS servers and set our custom one
    res.nscount = 1;
    memcpy(&res.nsaddr_list[0], &dns_addr, sizeof(dns_addr));

    // Perform DNS query for A record
    int len = res_nquery(&res, hostname, ns_c_in, ns_t_a, answer, sizeof(answer));
    if (len < 0) {
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Direct DNS query failed for %s via %s (h_errno: %d)", hostname,
                      dns_server, h_errno);
        res_nclose(&res);
        return false;
    }

    // Parse DNS response
    if (ns_initparse(answer, len, &msg) < 0) {
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " DNS response parsing failed for %s", hostname);
        res_nclose(&res);
        return false;
    }

    int ancount = ns_msg_count(msg, ns_s_an);
    if (ancount == 0) {
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " No A record found for %s via %s", hostname, dns_server);
        res_nclose(&res);
        return false;
    }

    // Get the first A record
    for (int i = 0; i < ancount; i++) {
        if (ns_parserr(&msg, ns_s_an, i, &rr) < 0)
            continue;

        if (ns_rr_type(rr) == ns_t_a && ns_rr_rdlen(rr) == 4) {
            struct in_addr addr;
            memcpy(&addr, ns_rr_rdata(rr), sizeof(addr));
            const char *ip_str = inet_ntoa(addr);

            if (strlen(ip_str) < buffer_size) {
                strcpy(ip_buffer, ip_str);
                C64_LOG_INFO("" NETWORK_LOG_PREFIX " Direct DNS resolved %s -> %s (via %s)", hostname, ip_str,
                             dns_server);
                res_nclose(&res);
                return true;
            }
        }
    }

    res_nclose(&res);
    return false;
}

/**
 * Query only the DNS server explicitly configured by the user.  Guessing
 * router addresses can resolve a hostname to an unrelated device.
 */
static bool resolve_hostname_with_fallback_dns(const char *hostname, const char *custom_dns, char *ip_buffer,
                                               size_t buffer_size)
{
    if (!hostname || !ip_buffer || buffer_size < 16) {
        return false;
    }

    if (custom_dns && custom_dns[0]) {
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Using configured DNS server: %s", custom_dns);
        return resolve_hostname_direct_dns(hostname, custom_dns, ip_buffer, buffer_size);
    }
    return false;
}
#endif

// Network helper functions
bool c64_init_networking(void)
{
#ifdef _WIN32
    WSADATA wsaData;
    int result = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (result != 0) {
        C64_LOG_ERROR("" NETWORK_LOG_PREFIX " WSAStartup failed: %d", result);
        return false;
    }
    C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Windows networking initialized");
#endif
    return true;
}

// Function to detect local machine's IP address
bool c64_detect_local_ip(char *ip_buffer, size_t buffer_size)
{
    if (!ip_buffer || buffer_size < 16) {
        return false;
    }

    // Initialize buffer
    strncpy(ip_buffer, "127.0.0.1", buffer_size - 1);
    ip_buffer[buffer_size - 1] = '\0';

#ifdef _WIN32
    // Windows implementation using GetAdaptersInfo
    PIP_ADAPTER_INFO adapter_info = NULL;
    ULONG out_buf_len = 0;
    DWORD ret_val = 0;

    // Get buffer size needed
    ret_val = GetAdaptersInfo(adapter_info, &out_buf_len);
    if (ret_val == ERROR_BUFFER_OVERFLOW) {
        adapter_info = (IP_ADAPTER_INFO *)malloc(out_buf_len);
        if (adapter_info != NULL) {
            ret_val = GetAdaptersInfo(adapter_info, &out_buf_len);
            if (ret_val == NO_ERROR) {
                PIP_ADAPTER_INFO adapter = adapter_info;
                while (adapter) {
                    // Skip loopback and inactive adapters
                    if (adapter->Type != MIB_IF_TYPE_LOOPBACK &&
                        strcmp(adapter->IpAddressList.IpAddress.String, "0.0.0.0") != 0) {
                        strncpy(ip_buffer, adapter->IpAddressList.IpAddress.String, buffer_size - 1);
                        ip_buffer[buffer_size - 1] = '\0';
                        C64_LOG_INFO("" NETWORK_LOG_PREFIX " Detected Windows IP address: %s (adapter: %s)", ip_buffer,
                                     adapter->AdapterName);
                        free(adapter_info);
                        return true;
                    }
                    adapter = adapter->Next;
                }
            }
            free(adapter_info);
        }
    }
    C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to detect Windows IP address, using fallback");
    return false;

#elif defined(__APPLE__) || defined(__linux__)
    // Unix/Linux/macOS implementation using getifaddrs
    struct ifaddrs *ifaddrs_ptr, *ifa;
    char host[NI_MAXHOST];

    if (getifaddrs(&ifaddrs_ptr) == -1) {
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " getifaddrs failed: %s", strerror(errno));
        return false;
    }

    for (ifa = ifaddrs_ptr; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET) {
            continue;
        }

        // Skip loopback interface
        if (strcmp(ifa->ifa_name, "lo") == 0 || strcmp(ifa->ifa_name, "lo0") == 0) {
            continue;
        }

        int result = getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host, NI_MAXHOST, NULL, 0, NI_NUMERICHOST);
        if (result != 0) {
            continue;
        }

        // Skip if it's a localhost address
        if (strcmp(host, "127.0.0.1") == 0) {
            continue;
        }

        // We found a valid IP address
        strncpy(ip_buffer, host, buffer_size - 1);
        ip_buffer[buffer_size - 1] = '\0';
        C64_LOG_INFO("" NETWORK_LOG_PREFIX " Detected %s IP address: %s (interface: %s)",
#ifdef __APPLE__
                     "macOS",
#else
                     "Linux",
#endif
                     ip_buffer, ifa->ifa_name);
        freeifaddrs(ifaddrs_ptr);
        return true;
    }

    freeifaddrs(ifaddrs_ptr);
    C64_LOG_WARNING("" NETWORK_LOG_PREFIX " No suitable network interface found, using fallback");
    return false;

#else
    // Fallback for other platforms
    C64_LOG_WARNING("" NETWORK_LOG_PREFIX " IP detection not implemented for this platform, using fallback");
    return false;
#endif
}

bool c64_detect_local_ip_for_host(const char *remote_host, const char *custom_dns_server, char *ip_buffer,
                                  size_t buffer_size)
{
    if (!remote_host || remote_host[0] == '\0' || !ip_buffer || buffer_size < 16) {
        return false;
    }

    char remote_ip[64];
    if (!c64_resolve_hostname_with_dns(remote_host, custom_dns_server, remote_ip, sizeof(remote_ip))) {
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to resolve %s for IP auto-detection", remote_host);
        return false;
    }

    struct sockaddr_in remote_addr;
    memset(&remote_addr, 0, sizeof(remote_addr));
    remote_addr.sin_family = AF_INET;
    remote_addr.sin_port = htons(9);
    if (inet_pton(AF_INET, remote_ip, &remote_addr.sin_addr) != 1) {
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Invalid resolved IP for %s: %s", remote_host, remote_ip);
        return false;
    }

    socket_t sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock == INVALID_SOCKET_VALUE) {
        int error = c64_get_socket_error();
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to create UDP socket for IP auto-detection: %s",
                        c64_get_socket_error_string(error));
        return false;
    }

    if (connect(sock, (struct sockaddr *)&remote_addr, sizeof(remote_addr)) != 0) {
        int error = c64_get_socket_error();
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to connect UDP socket for IP auto-detection: %s",
                        c64_get_socket_error_string(error));
        close(sock);
        return false;
    }

    struct sockaddr_in local_addr;
    socklen_t local_len = sizeof(local_addr);
    if (getsockname(sock, (struct sockaddr *)&local_addr, &local_len) != 0) {
        int error = c64_get_socket_error();
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to query local IP for %s: %s", remote_host,
                        c64_get_socket_error_string(error));
        close(sock);
        return false;
    }

    if (inet_ntop(AF_INET, &local_addr.sin_addr, ip_buffer, (socklen_t)buffer_size) == NULL) {
        int error = c64_get_socket_error();
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to format local IP for %s: %s", remote_host,
                        c64_get_socket_error_string(error));
        close(sock);
        return false;
    }

    close(sock);
    C64_LOG_INFO("" NETWORK_LOG_PREFIX " Detected route-based OBS IP address: %s (target: %s)", ip_buffer, remote_host);
    return true;
}

void c64_cleanup_networking(void)
{
#ifdef _WIN32
    WSACleanup();
    C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Windows networking cleaned up");
#endif
}

int c64_get_socket_error(void)
{
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

const char *c64_get_socket_error_string(int error)
{
#ifdef _WIN32
    static char buffer[256];
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, error,
                   MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buffer, sizeof(buffer), NULL);
    return buffer;
#else
    return strerror(error);
#endif
}

// Enhanced hostname resolution with custom DNS server support
bool c64_resolve_hostname(const char *hostname, char *ip_buffer, size_t buffer_size)
{
    return c64_resolve_hostname_with_dns(hostname, NULL, ip_buffer, buffer_size);
}

// Resolve hostname to IP address with custom DNS server option
bool c64_resolve_hostname_with_dns(const char *hostname, const char *custom_dns_server, char *ip_buffer,
                                   size_t buffer_size)
{
    if (!hostname || !ip_buffer || buffer_size < 16) {
        return false;
    }

    // If it's already an IP address, copy it directly
    struct sockaddr_in sa;
    if (inet_pton(AF_INET, hostname, &sa.sin_addr) == 1) {
        strncpy(ip_buffer, hostname, buffer_size - 1);
        ip_buffer[buffer_size - 1] = '\0';
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Input '%s' is already an IP address", hostname);
        return true;
    }

    C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Attempting to resolve hostname: %s", hostname);

    // Try system DNS resolution first (works for public hostnames and properly configured local DNS)
    struct addrinfo hints, *result = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET; // IPv4 only
    hints.ai_socktype = SOCK_STREAM;

    int status = getaddrinfo(hostname, NULL, &hints, &result);
    if (status == 0 && result != NULL) {
        struct sockaddr_in *addr_in = (struct sockaddr_in *)result->ai_addr;
        if (inet_ntop(AF_INET, &addr_in->sin_addr, ip_buffer, (socklen_t)buffer_size) != NULL) {
            C64_LOG_INFO("" NETWORK_LOG_PREFIX " System DNS resolved '%s' to IP: %s", hostname, ip_buffer);
            freeaddrinfo(result);
            return true;
        }
    }

    if (result) {
        freeaddrinfo(result);
    }

    // Try with FQDN (dot suffix)
    char hostname_with_dot[256];
    snprintf(hostname_with_dot, sizeof(hostname_with_dot), "%s.", hostname);

    C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Trying FQDN resolution: %s", hostname_with_dot);

    status = getaddrinfo(hostname_with_dot, NULL, &hints, &result);
    if (status == 0 && result != NULL) {
        struct sockaddr_in *addr_in = (struct sockaddr_in *)result->ai_addr;
        if (inet_ntop(AF_INET, &addr_in->sin_addr, ip_buffer, (socklen_t)buffer_size) != NULL) {
            C64_LOG_INFO("" NETWORK_LOG_PREFIX " FQDN resolved '%s' to IP: %s", hostname_with_dot, ip_buffer);
            freeaddrinfo(result);
            return true;
        }
    }

    if (result) {
        freeaddrinfo(result);
    }

#if !defined(_WIN32)
    // On Linux/macOS: Try direct DNS server queries (bypasses systemd-resolved issues)
    C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " System DNS failed, trying direct DNS server queries");

    if (resolve_hostname_with_fallback_dns(hostname, custom_dns_server, ip_buffer, buffer_size)) {
        return true;
    }

    // Also try FQDN with direct DNS
    if (resolve_hostname_with_fallback_dns(hostname_with_dot, custom_dns_server, ip_buffer, buffer_size)) {
        return true;
    }
#endif

    C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to resolve hostname '%s' using all available methods", hostname);
    return false;
}

socket_t c64_create_udp_socket(uint32_t port, bool *port_in_use)
{
    if (port_in_use) {
        *port_in_use = false;
    }

    socket_t sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock == INVALID_SOCKET_VALUE) {
        int error = c64_get_socket_error();
        C64_LOG_ERROR("" NETWORK_LOG_PREFIX " Failed to create UDP socket: %s", c64_get_socket_error_string(error));
        return INVALID_SOCKET_VALUE;
    }

    // Set close-on-exec flag to prevent child processes from inheriting the socket
#ifndef _WIN32
    int fd_flags = fcntl(sock, F_GETFD);
    if (fd_flags >= 0) {
        fcntl(sock, F_SETFD, fd_flags | FD_CLOEXEC);
    }
#endif

    // Configure UDP socket buffer sizes for high-frequency packet reception
    // C64 Stream video stream: ~3400 packets/sec × 780 bytes = ~2.6 Mbps
    // We need large enough buffers to handle temporary bursts and OS scheduling delays
#ifdef _WIN32
    // Windows: Increase receive buffer to handle high packet rates
    // Default Windows UDP buffer is often only 8KB, insufficient for C64 Stream video streams
    int recv_buffer_size = 2 * 1024 * 1024; // 2MB receive buffer
    if (setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (char *)&recv_buffer_size, sizeof(recv_buffer_size)) < 0) {
        int error = c64_get_socket_error();
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to set UDP receive buffer size to %d bytes: %s",
                        recv_buffer_size, c64_get_socket_error_string(error));
    } else {
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Set UDP receive buffer to %d bytes for high-frequency packet handling",
                      recv_buffer_size);
    }

    // Windows: Disable UDP checksum validation for performance (optional optimization)
    // This can reduce CPU overhead for high-frequency UDP streams
    BOOL udp_nochecksum = FALSE; // Keep checksums enabled for reliability
    if (setsockopt(sock, IPPROTO_UDP, UDP_NOCHECKSUM, (char *)&udp_nochecksum, sizeof(udp_nochecksum)) < 0) {
        // This option may not be available on all Windows versions, so don't log an error
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " UDP_NOCHECKSUM option not supported on this system");
    }
#else
    // Linux/macOS: Increase receive buffer to handle burst packet transmission in E2E tests
    // System drops packets (RcvbufErrors) with 1MB buffer - E2E sends 19K packets in ~5s
    // 16MB buffer to ensure no drops even if thread is stalled for seconds
    int recv_buffer_size = 16 * 1024 * 1024;

    // Try to set large buffer
    if (setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &recv_buffer_size, sizeof(recv_buffer_size)) < 0) {
        int error = c64_get_socket_error();
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to set UDP receive buffer size to %d bytes: %s",
                        recv_buffer_size, c64_get_socket_error_string(error));

        // Fallback to 4MB if 16MB fails (likely due to rmem_max)
        recv_buffer_size = 4 * 1024 * 1024;
        if (setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &recv_buffer_size, sizeof(recv_buffer_size)) < 0) {
            // Just verify we at least tried
        }
    } else {
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Set UDP receive buffer to %d bytes", recv_buffer_size);
    }
#endif

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int error = c64_get_socket_error();
        const bool address_in_use =
#ifdef _WIN32
            error == WSAEADDRINUSE;
#else
            error == EADDRINUSE;
#endif
        if (address_in_use) {
            C64_LOG_ERROR(
                "" NETWORK_LOG_PREFIX
                " UDP port %u is already in use. Configure unique video/audio ports for each C64 Stream source.",
                port);
            if (port_in_use) {
                *port_in_use = true;
            }
        } else {
            C64_LOG_ERROR("" NETWORK_LOG_PREFIX " Failed to bind UDP socket to port %u: %s", port,
                          c64_get_socket_error_string(error));
        }
        close(sock);
        return INVALID_SOCKET_VALUE;
    }

    // Set socket to non-blocking
#ifdef _WIN32
    u_long mode = 1;
    if (ioctlsocket(sock, FIONBIO, &mode) != 0) {
        int error = c64_get_socket_error();
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to set socket non-blocking: %s",
                        c64_get_socket_error_string(error));
    }
#else
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    }
#endif

    C64_LOG_INFO("" NETWORK_LOG_PREFIX " Created optimized UDP socket on port %u", port);

#ifdef _WIN32
    // Windows: Small delay to ensure socket is fully ready for receiving
    // This helps with reconnection scenarios where port was recently closed
    os_sleep_ms(50); // 50ms delay
#endif

    return sock;
}

bool c64_owns_udp_port(const char *ip, uint32_t port)
{
    struct in_addr address;
    if (inet_pton(AF_INET, ip, &address) != 1 || address.s_addr == htonl(INADDR_ANY)) {
        return false;
    }
    bool owned = false;
#ifdef _WIN32
    // Another program can have the port at this one address beside the caller's
    // socket. Windows binds to a group, but not to a broadcast address.
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)port);
    to.sin_addr = address;
    const socket_t sock = IN_MULTICAST(ntohl(address.s_addr)) ? INVALID_SOCKET_VALUE : socket(AF_INET, SOCK_DGRAM, 0);
    if (sock != INVALID_SOCKET_VALUE) {
        owned = bind(sock, (struct sockaddr *)&to, sizeof(to)) == 0;
        close(sock);
    }
#else
    (void)port; // bound for all addresses, so nobody else has it
    // A successful bind would not do: it accepts groups and broadcast addresses.
    struct ifaddrs *interfaces = NULL;
    if (getifaddrs(&interfaces) != 0) {
        return false;
    }
    for (const struct ifaddrs *i = interfaces; i && !owned; i = i->ifa_next) {
        owned = i->ifa_addr && i->ifa_addr->sa_family == AF_INET &&
                ((const struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == address.s_addr;
    }
    freeifaddrs(interfaces);
#endif
    return owned;
}

// Quick connectivity test with moderate timeout (for async retry tasks)
// Waits for a non-blocking connect() to finish. Returns >0 when the socket is
// writable (check SO_ERROR for the outcome), 0 on timeout and <0 on error.
// poll() rather than select(): FD_SET on a descriptor at or above FD_SETSIZE
// (1024 on Linux and macOS) writes past the fd_set, and a long-running OBS
// process with many sources and plugins can hold that many descriptors.
static int c64_wait_socket_writable(socket_t sock, int timeout_ms)
{
#ifdef _WIN32
    WSAPOLLFD poll_fd = {0};
    poll_fd.fd = sock;
    poll_fd.events = POLLWRNORM;
    return WSAPoll(&poll_fd, 1, timeout_ms);
#else
    struct pollfd poll_fd = {0};
    poll_fd.fd = sock;
    poll_fd.events = POLLOUT;
    const uint64_t deadline_ns = os_gettime_ns() + (uint64_t)timeout_ms * 1000000ULL;
    for (;;) {
        const uint64_t now_ns = os_gettime_ns();
        const int remaining_ms = now_ns >= deadline_ns ? 0 : (int)((deadline_ns - now_ns + 999999ULL) / 1000000ULL);
        const int result = poll(&poll_fd, 1, remaining_ms);
        if (result >= 0 || errno != EINTR) {
            return result;
        }
    }
#endif
}

bool c64_test_connectivity(const char *ip, uint32_t port)
{
    if (!ip || strlen(ip) == 0) {
        return false;
    }

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_INET;

    struct addrinfo *res = NULL;
    if (getaddrinfo(ip, port_str, &hints, &res) != 0 || !res) {
        return false;
    }

    bool ok = false;

    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        socket_t sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == INVALID_SOCKET_VALUE) {
            continue;
        }

        // Set socket to non-blocking for timeout control
#ifdef _WIN32
        u_long non_blocking = 1;
        if (ioctlsocket(sock, FIONBIO, &non_blocking) != 0) {
            close(sock);
            continue;
        }
#else
        int flags = fcntl(sock, F_GETFL, 0);
        if (flags == -1 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) == -1) {
            close(sock);
            continue;
        }
#endif

        // Attempt connection (will return immediately with EINPROGRESS/WSAEWOULDBLOCK)
        int connect_result = connect(sock, ai->ai_addr, (socklen_t)ai->ai_addrlen);
        if (connect_result == 0) {
            close(sock);
            ok = true;
            break;
        }

        int error = c64_get_socket_error();
#ifdef _WIN32
        if (error != WSAEWOULDBLOCK) {
#else
        if (error != EINPROGRESS) {
#endif
            close(sock);
            continue;
        }

        // Universal moderate timeout for connectivity tests
        // 250ms: Fast enough to prevent UI blocking, long enough for most real connections
        int wait_result = c64_wait_socket_writable(sock, 250);

        if (wait_result <= 0) {
            close(sock);
            continue;
        }

        // Check if connection succeeded or failed
        int sock_error;
        socklen_t len = sizeof(sock_error);
#ifdef _WIN32
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&sock_error, &len) != 0) {
#else
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &sock_error, &len) != 0) {
#endif
            close(sock);
            continue;
        }

        close(sock);
        if (sock_error == 0) {
            ok = true;
            break;
        }
    }

    freeaddrinfo(res);
    return ok;
}

bool c64_test_connectivity_any(const char *host, const uint32_t *ports, size_t port_count, int timeout_ms)
{
    if (!host || !host[0] || !ports || !port_count || port_count > 4) {
        return false;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_INET;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        return false;
    }
    socket_t socks[4];
    size_t open_count = 0;
    bool ok = false;
    bool pending[4] = {false};
    for (size_t i = 0; i < port_count && !ok; i++) {
        struct sockaddr_in addr = *(const struct sockaddr_in *)res->ai_addr;
        addr.sin_port = htons((uint16_t)ports[i]);
        socket_t sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET_VALUE) {
            continue;
        }
#ifdef _WIN32
        u_long non_blocking = 1;
        ioctlsocket(sock, FIONBIO, &non_blocking);
#else
        fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);
#endif
        ok = connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0;
        // Any other error, such as an unreachable network, is final.
#ifdef _WIN32
        pending[open_count] = !ok && WSAGetLastError() == WSAEWOULDBLOCK;
#else
        pending[open_count] = !ok && errno == EINPROGRESS;
#endif
        socks[open_count++] = sock;
    }
    freeaddrinfo(res);

    // All connects run concurrently; the first one to complete decides.
    const uint64_t deadline_ns = os_gettime_ns() + (uint64_t)timeout_ms * 1000000ULL;
    while (!ok) {
        const uint64_t now_ns = os_gettime_ns();
        if (now_ns >= deadline_ns) {
            break;
        }
        const int remaining_ms = (int)((deadline_ns - now_ns + 999999ULL) / 1000000ULL);
#ifdef _WIN32
        WSAPOLLFD fds[4] = {0};
#else
        struct pollfd fds[4] = {0};
#endif
        size_t watched = 0;
        size_t map[4];
        for (size_t i = 0; i < open_count; i++) {
            if (!pending[i]) {
                continue;
            }
            fds[watched].fd = socks[i];
#ifdef _WIN32
            fds[watched].events = POLLWRNORM;
#else
            fds[watched].events = POLLOUT;
#endif
            map[watched++] = i;
        }
        if (!watched) {
            break;
        }
#ifdef _WIN32
        const int ready = WSAPoll(fds, (ULONG)watched, remaining_ms);
#else
        const int ready = poll(fds, (nfds_t)watched, remaining_ms);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
#endif
        if (ready <= 0) {
            break;
        }
        for (size_t w = 0; w < watched; w++) {
            if (!fds[w].revents) {
                continue;
            }
            int sock_error = 0;
            socklen_t len = sizeof(sock_error);
            if (getsockopt(socks[map[w]], SOL_SOCKET, SO_ERROR, (char *)&sock_error, &len) == 0 && sock_error == 0) {
                ok = true;
            }
            pending[map[w]] = false;
        }
    }
    for (size_t i = 0; i < open_count; i++) {
        close(socks[i]);
    }
    return ok;
}

socket_t c64_create_tcp_socket(const char *ip, uint32_t port)
{
    if (!ip || strlen(ip) == 0) {
        C64_LOG_ERROR("" NETWORK_LOG_PREFIX " Invalid host provided");
        return INVALID_SOCKET_VALUE;
    }

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_INET;

    struct addrinfo *res = NULL;
    if (getaddrinfo(ip, port_str, &hints, &res) != 0 || !res) {
        C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to resolve host: %s", ip);
        return INVALID_SOCKET_VALUE;
    }

    socket_t connected = INVALID_SOCKET_VALUE;

    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        socket_t sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == INVALID_SOCKET_VALUE) {
            continue;
        }
#ifdef SO_NOSIGPIPE
        // macOS: no MSG_NOSIGNAL; suppress SIGPIPE for this socket instead.
        const int no_sigpipe = 1;
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif

        // Set socket to non-blocking for timeout control
#ifdef _WIN32
        u_long non_blocking = 1;
        if (ioctlsocket(sock, FIONBIO, &non_blocking) != 0) {
            C64_LOG_ERROR("" NETWORK_LOG_PREFIX " Failed to set socket non-blocking");
            close(sock);
            continue;
        }
#else
        int flags = fcntl(sock, F_GETFL, 0);
        if (flags == -1 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) == -1) {
            C64_LOG_ERROR("" NETWORK_LOG_PREFIX " Failed to set socket non-blocking");
            close(sock);
            continue;
        }
#endif

        // Attempt connection (will return immediately with EINPROGRESS/WSAEWOULDBLOCK)
        int connect_result = connect(sock, ai->ai_addr, (socklen_t)ai->ai_addrlen);
        if (connect_result == 0) {
            // Connected immediately (rare case)
#ifdef _WIN32
            u_long blocking = 0;
            ioctlsocket(sock, FIONBIO, &blocking);
#else
            fcntl(sock, F_SETFL, flags);
#endif
            connected = sock;
            break;
        }

        int error = c64_get_socket_error();
#ifdef _WIN32
        if (error != WSAEWOULDBLOCK) {
#else
        if (error != EINPROGRESS) {
#endif
            close(sock);
            continue;
        }

        // Two-stage timeout: fast for local networks, fallback for internet connections
        // First try: 100ms timeout for local network responsiveness
        int wait_result = c64_wait_socket_writable(sock, 100);

        if (wait_result == 0) {
            // Fast timeout - try longer timeout for internet connections
            C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Fast connection attempt to %s:%u timed out, trying slower timeout...",
                          ip, port);

            // Second try: 1.5 second timeout for internet connections
            wait_result = c64_wait_socket_writable(sock, 1500);

            if (wait_result == 0) {
                close(sock);
                continue;
            }
        }

        if (wait_result < 0) {
            close(sock);
            continue;
        }

        // Check if connection succeeded or failed
        int sock_error;
        socklen_t len = sizeof(sock_error);
#ifdef _WIN32
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&sock_error, &len) != 0) {
#else
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &sock_error, &len) < 0) {
#endif
            close(sock);
            continue;
        }

        if (sock_error != 0) {
            close(sock);
            continue;
        }

        // Restore blocking mode
#ifdef _WIN32
        u_long blocking = 0;
        ioctlsocket(sock, FIONBIO, &blocking);
#else
        fcntl(sock, F_SETFL, flags);
#endif

        connected = sock;
        break;
    }

    freeaddrinfo(res);

    if (connected != INVALID_SOCKET_VALUE) {
        C64_LOG_DEBUG("" NETWORK_LOG_PREFIX " Connected to C64 Ultimate at %s:%u", ip, port);
        return connected;
    }

    C64_LOG_WARNING("" NETWORK_LOG_PREFIX " Failed to connect to C64 Ultimate at %s:%u", ip, port);
    return INVALID_SOCKET_VALUE;
}
