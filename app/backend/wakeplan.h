#pragma once

#include <QHostAddress>
#include <QList>
#include <QString>

// secure-desktop-stream: where Wake-on-LAN packets may go (LAN only).
//
// Magic packets are sent only on physical LAN interfaces (never VPN/tunnel, AirDrop/AWDL,
// bridge or point-to-point links, nor interfaces without broadcast) and only to:
//  - a known private/link-local IPv4 address of the host that lies inside the subnet of such
//    an interface, and that subnet's directed broadcast;
//  - a known unique-local IPv6 address of the host inside such an interface's prefix, or a
//    known link-local one whose scope names such an interface, and the
//    all-nodes link-local multicast group (ff02::1) on the interface(s) where the host was
//    last seen.
// Never the limited broadcast 255.255.255.255, never other subnets the client happens to be
// on, and nothing for a host address that is not on a local physical LAN.
namespace WakePlan
{

struct NicAddress
{
    QHostAddress ip;
    int prefixLength = -1;
    QHostAddress broadcast; // null when the OS reports none
};

struct Nic
{
    QString name;
    bool up = false;
    bool loopback = false;
    bool pointToPoint = false;
    bool canBroadcast = false;
    QList<NicAddress> addresses;
};

struct HostAddress
{
    QHostAddress address;
    quint16 basePort = 0;
};

struct Target
{
    QHostAddress address;
    // HTTP base port of a host address; 0 for broadcast/multicast (try every known base port)
    quint16 basePort = 0;
    QString nic;
};

// True for an interface that may carry magic packets: up, not loopback, not point-to-point,
// broadcast-capable, and not named like a tunnel/VPN/virtual/AWDL/bridge interface
// (utun, tun, tap, ipsec, ppp, wg, gif, stf, awdl, llw, bridge, ...).
bool isPhysicalLanInterface(const Nic& nic);

// The wake targets for a host known under hostAddresses, given the client's interfaces.
// Pure: no system calls. Each address appears once.
QList<Target> planTargets(const QList<Nic>& nics, const QList<HostAddress>& hostAddresses);

// The client's interfaces as reported by QNetworkInterface.
QList<Nic> systemInterfaces();

}
