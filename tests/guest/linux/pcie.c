/*
 * pcie: the /init with which the PCIe tests boot Raspberry Pi OS's kernel
 * from an NVMe drive.
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It runs from the root file system on the drive. It loads the modules
 * of the Intel igb Ethernet driver that the drive holds in /lib/modules,
 * brings eth0 up and sends Ethernet frames of a local experimental type
 * to the broadcast address, each "raspi5b pcie ping", until a frame of
 * that type comes back saying "raspi5b pcie pong", which the test on the
 * other end of the link sends for each ping. It reports each step
 * through the kernel log, which reaches the console, and powers off.
 */

#define PROGRAM "pcie"
#include "init.h"

#define AF_INET             2
#define AF_PACKET           17
#define SOCK_DGRAM          2
#define SOCK_RAW            3
#define SOL_SOCKET          1
#define SO_RCVTIMEO         20

#define SIOCGIFFLAGS        0x8913
#define SIOCSIFFLAGS        0x8914
#define SIOCGIFHWADDR       0x8927
#define SIOCGIFINDEX        0x8933
#define IFF_UP              0x1

/* The frames' type: IEEE 802's first local experimental EtherType */
#define ETH_TYPE            0x88b5
#define ETH_ALEN            6
#define ETH_HLEN            14
#define ETH_ZLEN            60

#define IFNAME              "eth0"
#define PING                "raspi5b pcie ping"
#define PONG                "raspi5b pcie pong"

/* How long eth0 has to appear, and the pong, in 10 ms and 100 ms steps */
#define IF_WAIT             1000
#define PING_TRIES          300

static const char *const modules[] = {
    "/lib/modules/i2c-algo-bit.ko",
    "/lib/modules/igb.ko",
};

struct ifreq {
    char name[16];
    union {
        u16 flags;
        int index;
        struct {
            u16 family;
            u8 data[14];
        } addr;
        u8 pad[24];
    };
};

struct sockaddr_ll {
    u16 family;
    u16 protocol;
    int ifindex;
    u16 hatype;
    u8 pkttype;
    u8 halen;
    u8 addr[8];
};

static u16 be16(u16 value)
{
    return (u16)(value << 8 | value >> 8);
}

static void load_module(const char *path)
{
    int fd = open_file(path, O_RDONLY);

    if (fd < 0 || syscall(SYS_finit_module, fd, "", 0, 0)) {
        fail(path);
    }
    syscall(SYS_close, fd, 0, 0, 0);
    say("loaded ", path);
}

/* The MAC address as text, in @out of 18 bytes */
static void mac_text(char *out, const u8 *mac)
{
    for (int i = 0; i < ETH_ALEN; i++) {
        out[3 * i] = "0123456789abcdef"[mac[i] >> 4];
        out[3 * i + 1] = "0123456789abcdef"[mac[i] & 15];
        out[3 * i + 2] = i < ETH_ALEN - 1 ? ':' : 0;
    }
}

void init_main(void)
{
    static u8 frame[ETH_ZLEN], reply[1536];
    struct { s64 sec, usec; } timeout = { 0, 100000 };
    struct sockaddr_ll ll;
    struct ifreq ifr;
    char mac[18];
    int ctl, sock, i;

    open_log();
    say("running from the root file system", "");
    for (unsigned m = 0; m < sizeof(modules) / sizeof(modules[0]); m++) {
        load_module(modules[m]);
    }

    /* eth0 appears once igb has probed the device */
    ctl = syscall(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0);
    memset(&ifr, 0, sizeof(ifr));
    memcpy(ifr.name, IFNAME, sizeof(IFNAME));
    for (i = 0; i < IF_WAIT; i++) {
        if (!syscall(SYS_ioctl, ctl, SIOCGIFINDEX, &ifr, 0)) {
            break;
        }
        sleep_ms(10);
    }
    if (i == IF_WAIT) {
        fail(IFNAME);
    }
    memset(&ll, 0, sizeof(ll));
    ll.family = AF_PACKET;
    ll.protocol = be16(ETH_TYPE);
    ll.ifindex = ifr.index;
    ll.halen = ETH_ALEN;
    memset(ll.addr, 0xff, ETH_ALEN);

    if (syscall(SYS_ioctl, ctl, SIOCGIFHWADDR, &ifr, 0)) {
        fail("SIOCGIFHWADDR");
    }
    mac_text(mac, ifr.addr.data);
    say(IFNAME " has address ", mac);
    memset(frame, 0xff, ETH_ALEN);
    memcpy(frame + ETH_ALEN, ifr.addr.data, ETH_ALEN);
    frame[12] = ETH_TYPE >> 8;
    frame[13] = ETH_TYPE & 0xff;
    memcpy(frame + ETH_HLEN, PING, length(PING));

    if (syscall(SYS_ioctl, ctl, SIOCGIFFLAGS, &ifr, 0)) {
        fail("SIOCGIFFLAGS");
    }
    ifr.flags |= IFF_UP;
    if (syscall(SYS_ioctl, ctl, SIOCSIFFLAGS, &ifr, 0)) {
        fail("SIOCSIFFLAGS");
    }
    say(IFNAME " is up", "");

    sock = syscall(SYS_socket, AF_PACKET, SOCK_RAW, be16(ETH_TYPE), 0);
    if (sock < 0 || syscall(SYS_bind, sock, &ll, sizeof(ll), 0) ||
        syscall6(SYS_setsockopt, sock, SOL_SOCKET, SO_RCVTIMEO,
                 (s64)&timeout, sizeof(timeout), 0)) {
        fail("packet socket");
    }

    /* Until the link is up, frames go nowhere: send until one comes back */
    for (i = 0; i < PING_TRIES; i++) {
        s64 got;

        syscall6(SYS_sendto, sock, (s64)frame, sizeof(frame), 0, (s64)&ll,
                 sizeof(ll));
        got = syscall6(SYS_recvfrom, sock, (s64)reply, sizeof(reply) - 1, 0,
                       0, 0);
        if (got >= ETH_HLEN + (s64)length(PONG) &&
            starts_with((const char *)reply + ETH_HLEN, PONG)) {
            reply[ETH_HLEN + length(PONG)] = 0;
            say("received ", (const char *)reply + ETH_HLEN);
            say("powering off", "");
            power(REBOOT_POWER_OFF);
        }
    }
    fail("no reply");
}
