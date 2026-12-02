#pragma once

#include <QByteArray>
#include <QHostAddress>
#include <QList>
#include <QNetworkInterface>
#include <QString>

#include <functional>

// secure-desktop-stream: where Wake-on-LAN packets may go (LAN only).
//
// Magic packets are sent only on physical LAN interfaces and only to:
//  - a known private/link-local IPv4 address of the host that lies inside the subnet of such
//    an interface, and that subnet's directed broadcast;
//  - a known unique-local IPv6 address of the host inside such an interface's prefix, or a
//    known link-local one whose scope names such an interface, and the all-nodes link-local
//    multicast group (ff02::1) on the interface(s) where the host was last seen.
// Never the limited broadcast 255.255.255.255, never other subnets the client happens to be
// on, nothing for a host address that is not on a local physical LAN, and nothing that another
// (non-LAN) interface claims with a more specific subnet. Every socket is bound to the planned
// interface before sending; a target whose bind fails is skipped.
namespace WakePlan
{

enum class Os
{
    MacOS,
    Linux,
    Windows,
    Other,
};

// The OS this binary was built for.
Os currentOs();

enum class Kind
{
    Ethernet,
    Wifi,
    Other,
};

struct NicAddress
{
    QHostAddress ip;
    int prefixLength = -1;
    QHostAddress broadcast; // as reported by the OS; only a hint (see planTargets)
};

struct Nic
{
    QString name;
    int index = 0;
    Kind kind = Kind::Other;
    bool up = false; // up and running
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
    int nicIndex = 0;
    // The planned interface's own address of the same family; the socket is bound to it
    QHostAddress localAddress;
};

// True for an interface that may carry magic packets: up and running, not loopback, not
// point-to-point, broadcast-capable, of type Ethernet or Wi-Fi, named like a physical LAN
// interface on this OS (macOS: en<digits>; Linux: eth*, en*, wl*) and not named like a
// tunnel/VPN/virtual/AWDL/bridge interface (utun, tun, tap, ipsec, ppp, wg, gif, stf, zt,
// feth, vnic, awdl, llw, bridge, ...).
bool isPhysicalLanInterface(const Nic& nic, Os os = currentOs());

// The wake targets for a host known under hostAddresses, given the client's interfaces.
// Pure: no system calls. Each address appears once per interface.
QList<Target> planTargets(const QList<Nic>& nics, const QList<HostAddress>& hostAddresses, Os os = currentOs());

// Maps what QNetworkInterface reports to a Nic (pure, so the mapping can be tested).
Nic toNic(const QString& name,
          int index,
          QNetworkInterface::InterfaceFlags flags,
          QNetworkInterface::InterfaceType type,
          const QList<QNetworkAddressEntry>& entries);

// The client's interfaces as reported by QNetworkInterface.
QList<Nic> systemInterfaces();

// One socket option that ties a socket to the planned interface.
struct BindOption
{
    enum class Type
    {
        BoundIf4,     // macOS IP_BOUND_IF (interface index)
        BoundIf6,     // macOS IPV6_BOUND_IF (interface index)
        BindToDevice, // Linux SO_BINDTODEVICE (interface name)
        UnicastIf4,   // Windows IP_UNICAST_IF (interface index, network byte order)
        UnicastIf6,   // Windows IPV6_UNICAST_IF (interface index)
    };
    Type type;
    quint32 index = 0;
    QByteArray name;

    bool operator==(const BindOption& o) const { return type == o.type && index == o.index && name == o.name; }
};

// The options that bind a socket for `target` to its interface on `os`; empty when the OS has
// no supported way (the target is then skipped).
QList<BindOption> bindOptions(const Target& target, Os os = currentOs());

// Applies one option to a native socket; false if the OS refuses it.
bool applyBindOption(qintptr socketDescriptor, const BindOption& option);

using BindOptionApplier = std::function<bool(qintptr, const BindOption&)>;

// Binds an already created (and address-bound) socket to the planned interface. False when
// there is no supported option or any option fails: the caller must not send on it.
bool bindToPlannedInterface(qintptr socketDescriptor,
                            const Target& target,
                            Os os = currentOs(),
                            const BindOptionApplier& apply = applyBindOption);

}
