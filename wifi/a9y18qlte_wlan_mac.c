/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "a9y18qlte_wlan_mac"

#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <log/log.h>

static const char* kMacPath = "/mnt/vendor/efs/wifi/.mac.info";
static const char* kIface = "wlan0";

static int parse_mac(const char* s, unsigned char out[6]) {
    unsigned int b[6];
    if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return -1;
    }
    for (int i = 0; i < 6; i++) {
        out[i] = (unsigned char)b[i];
    }
    return 0;
}

int main(void) {
    char buf[64] = {0};
    unsigned char mac[6];

    int fd = open(kMacPath, O_RDONLY);
    if (fd < 0) {
        ALOGW("Cannot open %s: %s", kMacPath, strerror(errno));
        return 0;
    }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0 || parse_mac(buf, mac) != 0) {
        ALOGW("Invalid MAC in %s", kMacPath);
        return 0;
    }

    for (int i = 0; i < 60; i++) {
        if (if_nametoindex(kIface) != 0) {
            break;
        }
        sleep(1);
    }

    if (if_nametoindex(kIface) == 0) {
        ALOGW("%s did not appear within timeout", kIface);
        return 0;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        ALOGE("socket failed: %s", strerror(errno));
        return 1;
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strlcpy(ifr.ifr_name, kIface, IFNAMSIZ);
    if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP)) {
        ifr.ifr_flags &= ~IFF_UP;
        ioctl(sock, SIOCSIFFLAGS, &ifr);
    }

    memset(&ifr, 0, sizeof(ifr));
    strlcpy(ifr.ifr_name, kIface, IFNAMSIZ);
    ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
    memcpy(ifr.ifr_hwaddr.sa_data, mac, 6);
    if (ioctl(sock, SIOCSIFHWADDR, &ifr) < 0) {
        ALOGE("SIOCSIFHWADDR on %s failed: %s", kIface, strerror(errno));
        close(sock);
        return 1;
    }

    close(sock);
    ALOGI("Applied factory WLAN MAC from %s", kMacPath);
    return 0;
}
