/*
 * What the /init programs of the Linux tests share to use Ethernet: finding
 * an interface by its driver, and exchanging frames with the test on the
 * other end of its link.
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * net_ping() sends frames of a local experimental type to the broadcast
 * address, each "raspi5b PROGRAM ping", until a frame of that type comes
 * back saying "raspi5b PROGRAM pong", which the test sends for each ping.
 */

#ifndef NET_H
#define NET_H

#include "init.h"

#define AF_INET             2
#define AF_PACKET           17
#define SOCK_DGRAM          2
#define SOCK_RAW            3
#define SOL_SOCKET          1
#define SO_RCVTIMEO         20

#define SIOCGIFNAME         0x8910
#define SIOCGIFFLAGS        0x8913
#define SIOCSIFFLAGS        0x8914
#define SIOCGIFHWADDR       0x8927
#define SIOCETHTOOL         0x8946
#define ETHTOOL_GDRVINFO    0x3
#define IFF_UP              0x1

/* The frames' type: IEEE 802's first local experimental EtherType */
#define ETH_TYPE            0x88b5
#define ETH_ALEN            6
#define ETH_HLEN            14
#define ETH_ZLEN            60

#define NET_PING            "raspi5b " PROGRAM " ping"
#define NET_PONG            "raspi5b " PROGRAM " pong"

/* How long the interface has to appear, and the pong, in 10 and 100 ms steps */
#define IF_WAIT             1000
#define PING_TRIES          300
/* Interface numbers to look through */
#define IF_MAX              16

struct ifreq {
    char name[16];
    union {
        u16 flags;
        int index;
        struct {
            u16 family;
            u8 data[14];
        } addr;
        void *ptr;
        u8 pad[24];
    };
};

struct ethtool_drvinfo {
    u32 cmd;
    char driver[32];
    char other[160];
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

/* The MAC address as text, in @out of 18 bytes */
static inline void mac_text(char *out, const u8 *mac)
{
    for (int i = 0; i < ETH_ALEN; i++) {
        out[3 * i] = "0123456789abcdef"[mac[i] >> 4];
        out[3 * i + 1] = "0123456789abcdef"[mac[i] & 15];
        out[3 * i + 2] = i < ETH_ALEN - 1 ? ':' : 0;
    }
}

/* Wait for the interface of @driver, and return its number, with its name */
static inline int net_find(int ctl, const char *driver, char *name)
{
    for (int i = 0; i < IF_WAIT; i++) {
        for (int index = 1; index <= IF_MAX; index++) {
            struct ethtool_drvinfo info = { .cmd = ETHTOOL_GDRVINFO };
            struct ifreq ifr = { .index = index };

            if (syscall(SYS_ioctl, ctl, SIOCGIFNAME, &ifr, 0)) {
                continue;
            }
            ifr.ptr = &info;
            if (!syscall(SYS_ioctl, ctl, SIOCETHTOOL, &ifr, 0) &&
                starts_with(info.driver, driver)) {
                memcpy(name, ifr.name, sizeof(ifr.name));
                return index;
            }
        }
        sleep_ms(10);
    }
    fail(driver);
    return -1;
}

/* Bring up the interface of @driver and exchange a ping over it */
static inline void net_ping(const char *driver)
{
    static u8 frame[ETH_ZLEN], reply[1536];
    struct { s64 sec, usec; } timeout = { 0, 100000 };
    struct sockaddr_ll ll;
    struct ifreq ifr;
    char mac[18];
    int ctl, sock;

    ctl = syscall(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0);
    memset(&ifr, 0, sizeof(ifr));
    memset(&ll, 0, sizeof(ll));
    ll.family = AF_PACKET;
    ll.protocol = be16(ETH_TYPE);
    ll.ifindex = net_find(ctl, driver, ifr.name);
    ll.halen = ETH_ALEN;
    memset(ll.addr, 0xff, ETH_ALEN);

    if (syscall(SYS_ioctl, ctl, SIOCGIFHWADDR, &ifr, 0)) {
        fail("SIOCGIFHWADDR");
    }
    mac_text(mac, ifr.addr.data);
    say("the interface has address ", mac);
    memset(frame, 0xff, ETH_ALEN);
    memcpy(frame + ETH_ALEN, ifr.addr.data, ETH_ALEN);
    frame[12] = ETH_TYPE >> 8;
    frame[13] = ETH_TYPE & 0xff;
    memcpy(frame + ETH_HLEN, NET_PING, length(NET_PING));

    if (syscall(SYS_ioctl, ctl, SIOCGIFFLAGS, &ifr, 0)) {
        fail("SIOCGIFFLAGS");
    }
    ifr.flags |= IFF_UP;
    if (syscall(SYS_ioctl, ctl, SIOCSIFFLAGS, &ifr, 0)) {
        fail("SIOCSIFFLAGS");
    }
    say("the interface is up", "");

    sock = syscall(SYS_socket, AF_PACKET, SOCK_RAW, be16(ETH_TYPE), 0);
    if (sock < 0 || syscall(SYS_bind, sock, &ll, sizeof(ll), 0) ||
        syscall6(SYS_setsockopt, sock, SOL_SOCKET, SO_RCVTIMEO,
                 (s64)&timeout, sizeof(timeout), 0)) {
        fail("packet socket");
    }

    /* Until the link is up, frames go nowhere: send until one comes back */
    for (int i = 0; i < PING_TRIES; i++) {
        s64 got;

        syscall6(SYS_sendto, sock, (s64)frame, sizeof(frame), 0, (s64)&ll,
                 sizeof(ll));
        got = syscall6(SYS_recvfrom, sock, (s64)reply, sizeof(reply) - 1, 0,
                       0, 0);
        if (got >= ETH_HLEN + (s64)length(NET_PONG) &&
            starts_with((const char *)reply + ETH_HLEN, NET_PONG)) {
            reply[ETH_HLEN + length(NET_PONG)] = 0;
            say("received ", (const char *)reply + ETH_HLEN);
            syscall(SYS_close, sock, 0, 0, 0);
            syscall(SYS_close, ctl, 0, 0, 0);
            return;
        }
    }
    fail("no reply");
}

#endif /* NET_H */
