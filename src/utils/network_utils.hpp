#pragma once

#include <arpa/inet.h>
#include <curl/curl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <resolv.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <string>

namespace nuc_display::utils {

inline std::string get_primary_local_ip() {
    int sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock >= 0) {
        struct sockaddr_in serv_addr{};
        serv_addr.sin_family = AF_INET;
        serv_addr.sin_addr.s_addr = inet_addr("8.8.8.8");
        serv_addr.sin_port = htons(53);

        if (connect(sock, reinterpret_cast<const struct sockaddr*>(&serv_addr), sizeof(serv_addr)) == 0) {
            struct sockaddr_in name{};
            socklen_t namelen = sizeof(name);
            if (getsockname(sock, reinterpret_cast<struct sockaddr*>(&name), &namelen) == 0) {
                char ip_str[INET_ADDRSTRLEN];
                if (inet_ntop(AF_INET, &name.sin_addr, ip_str, sizeof(ip_str))) {
                    close(sock);
                    std::string ip(ip_str);
                    if (!ip.empty() && ip != "0.0.0.0" && ip.rfind("127.", 0) != 0) {
                        return ip;
                    }
                }
            }
        }
        close(sock);
    }

    struct ifaddrs* ifAddrStruct = nullptr;
    std::string ip = "127.0.0.1";

    if (getifaddrs(&ifAddrStruct) == 0) {
        for (struct ifaddrs* ifa = ifAddrStruct; ifa != nullptr; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr) continue;

            // Require both IFF_UP and IFF_RUNNING so disconnected interfaces are ignored
            if (ifa->ifa_addr->sa_family == AF_INET &&
                (ifa->ifa_flags & IFF_UP) &&
                (ifa->ifa_flags & IFF_RUNNING)) {
                void* tmpAddrPtr = &reinterpret_cast<struct sockaddr_in*>(ifa->ifa_addr)->sin_addr;
                char addressBuffer[INET_ADDRSTRLEN];
                if (inet_ntop(AF_INET, tmpAddrPtr, addressBuffer, INET_ADDRSTRLEN)) {
                    std::string address_str(addressBuffer);
                    std::string interface_name = ifa->ifa_name ? ifa->ifa_name : "";

                    if (interface_name != "lo" && !(ifa->ifa_flags & IFF_LOOPBACK) && address_str.rfind("127.", 0) != 0) {
                        if (interface_name.rfind("docker", 0) != 0 &&
                            interface_name.rfind("br-", 0) != 0 &&
                            interface_name.rfind("veth", 0) != 0 &&
                            interface_name.rfind("virbr", 0) != 0) {
                            ip = address_str;
                            break;
                        }
                    }
                }
            }
        }
        freeifaddrs(ifAddrStruct);
    }
    return ip;
}

inline bool has_network_connectivity() {
    std::string ip = get_primary_local_ip();
    return !ip.empty() && ip != "127.0.0.1";
}

inline void refresh_dns_resolver() {
    res_init();
}

inline void configure_curl_defaults(CURL* curl, long timeout_sec = 8L, long connect_timeout_sec = 4L) {
    if (!curl) return;
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_timeout_sec);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 100L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 5L);
}

inline bool is_curl_transport_error(CURLcode code) {
    switch (code) {
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY:
        case CURLE_COULDNT_CONNECT:
        case CURLE_OPERATION_TIMEDOUT:
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:
        case CURLE_GOT_NOTHING:
            return true;
        default:
            return false;
    }
}

} // namespace nuc_display::utils
