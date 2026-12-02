#include "wakeplan.h"

#include "lanpolicy.h"

#include <QRegularExpression>

#if defined(Q_OS_DARWIN)
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#elif defined(Q_OS_LINUX)
#include <net/if.h>
#include <sys/socket.h>
#elif defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

namespace {

// Second check after the per-OS allowlist: interface name prefixes that are never a physical
// LAN. VPN and tunnel devices (utun, tun, tap, ipsec, ppp, wg, gif, stf, zt, feth (ZeroTier on
// macOS), tailscale), AirDrop/low-latency WLAN (awdl, llw), bridges, virtual switches and VM
// NICs (bridge, br-, virbr, docker, veth, vmnet, vmenet, vboxnet, vnic (Parallels/VMware)) and
// the Wi-Fi access point and Apple internal interfaces (ap, anpi).
const char* const kVirtualPrefixes[] = {
    "utun", "tun", "tap", "ipsec", "ppp", "wg", "gif", "stf", "zt", "feth", "tailscale",
    "awdl", "llw",
    "bridge", "br-", "virbr", "docker", "veth", "vmnet", "vmenet", "vboxnet", "vnic",
    "ap", "anpi",
};

bool isIpv4(const QHostAddress& a)
{
    return a.protocol() == QAbstractSocket::IPv4Protocol;
}

bool isIpv6(const QHostAddress& a)
{
    return a.protocol() == QAbstractSocket::IPv6Protocol;
}

bool isLinkLocal6(const QHostAddress& a)
{
    return isIpv6(a) && a.isInSubnet(QHostAddress(QStringLiteral("fe80::")), 10);
}

bool validPrefix(const WakePlan::NicAddress& e)
{
    if (isIpv4(e.ip)) {
        return e.prefixLength >= 1 && e.prefixLength <= 32;
    }
    if (isIpv6(e.ip)) {
        return e.prefixLength >= 1 && e.prefixLength <= 128;
    }
    return false;
}

// The host address as a unicast target: a private/link-local IPv4 or a link-local/ULA IPv6
// address (IPv4-mapped IPv6 is treated as IPv4).
QHostAddress unicastHostAddress(const QHostAddress& address)
{
    bool mapped = false;
    const quint32 v4 = address.toIPv4Address(&mapped);
    QHostAddress a = mapped ? QHostAddress(v4) : address;
    if (a.isNull() || a.isMulticast() || a.isLoopback() || a == QHostAddress(QHostAddress::Broadcast) ||
            !LanPolicy::isPermittedWakeTarget(a)) {
        return QHostAddress();
    }
    return a;
}

// The subnet's directed broadcast, ip | ~mask. The OS-reported value is only a hint: it is
// used when it agrees and replaced when it does not (XNU, for example, reports the peer as
// the "broadcast" of a /31). /31 and /32 have no broadcast address.
QHostAddress directedBroadcast(const WakePlan::NicAddress& entry)
{
    if (!isIpv4(entry.ip) || entry.prefixLength < 1 || entry.prefixLength > 30) {
        return QHostAddress();
    }
    const quint32 mask = 0xFFFFFFFFu << (32 - entry.prefixLength);
    const QHostAddress computed((entry.ip.toIPv4Address() & mask) | ~mask);
    if (!entry.broadcast.isNull() && entry.broadcast == computed) {
        return entry.broadcast;
    }
    return computed;
}

// True when an interface that does not qualify for wake packets has a subnet more specific
// than `prefixLength` containing `address`: the kernel would route there, so the target is
// dropped even though the socket is bound.
bool claimedByOtherInterface(const QHostAddress& address,
                             int prefixLength,
                             const QList<WakePlan::Nic>& nics,
                             const QString& planned,
                             WakePlan::Os os)
{
    for (const WakePlan::Nic& other : nics) {
        if (other.name == planned || WakePlan::isPhysicalLanInterface(other, os)) {
            continue;
        }
        for (const WakePlan::NicAddress& e : other.addresses) {
            if (e.ip.protocol() == address.protocol() && validPrefix(e) &&
                    e.prefixLength > prefixLength && address.isInSubnet(e.ip, e.prefixLength)) {
                return true;
            }
        }
    }
    return false;
}

void addTarget(QList<WakePlan::Target>& targets,
               const QHostAddress& address,
               quint16 basePort,
               const WakePlan::Nic& nic,
               const QHostAddress& localAddress)
{
    // Defense in depth: every target must still be a LAN wake target, never the limited
    // broadcast address, and must have an address to bind to
    if (address.isNull() || localAddress.isNull() || address == QHostAddress(QHostAddress::Broadcast) ||
            !LanPolicy::isPermittedWakeTarget(address)) {
        return;
    }
    for (WakePlan::Target& t : targets) {
        if (t.nic == nic.name && t.address == address && t.address.scopeId() == address.scopeId()) {
            if (t.basePort == 0) {
                t.basePort = basePort;
            }
            return;
        }
    }
    targets.append({address, basePort, nic.name, nic.index, localAddress});
}

} // namespace

WakePlan::Os WakePlan::currentOs()
{
#if defined(Q_OS_DARWIN)
    return Os::MacOS;
#elif defined(Q_OS_LINUX)
    return Os::Linux;
#elif defined(Q_OS_WIN)
    return Os::Windows;
#else
    return Os::Other;
#endif
}

bool WakePlan::isPhysicalLanInterface(const Nic& nic, Os os)
{
    if (!nic.up || nic.loopback || nic.pointToPoint || !nic.canBroadcast || nic.name.isEmpty()) {
        return false;
    }
    if (nic.kind != Kind::Ethernet && nic.kind != Kind::Wifi) {
        return false;
    }
    const QString name = nic.name.toLower();
    switch (os) {
    case Os::MacOS: {
        static const QRegularExpression macLan(QStringLiteral("^en[0-9]+$"));
        if (!macLan.match(name).hasMatch()) {
            return false;
        }
        break;
    }
    case Os::Linux:
        if (!name.startsWith(QLatin1String("eth")) && !name.startsWith(QLatin1String("en")) &&
                !name.startsWith(QLatin1String("wl"))) {
            return false;
        }
        break;
    case Os::Windows:
    case Os::Other:
        break;
    }
    for (const char* prefix : kVirtualPrefixes) {
        if (name.startsWith(QLatin1String(prefix))) {
            return false;
        }
    }
    return true;
}

QList<WakePlan::Target> WakePlan::planTargets(const QList<Nic>& nics, const QList<HostAddress>& hostAddresses, Os os)
{
    QList<Target> targets;
    for (const Nic& nic : nics) {
        if (!isPhysicalLanInterface(nic, os)) {
            continue;
        }

        bool hostSeenHere = false;
        QHostAddress linkLocal;
        for (const NicAddress& entry : nic.addresses) {
            if (isLinkLocal6(entry.ip)) {
                linkLocal = entry.ip;
                if (linkLocal.scopeId().isEmpty()) {
                    linkLocal.setScopeId(nic.name);
                }
                break;
            }
        }

        for (const HostAddress& known : hostAddresses) {
            const QHostAddress host = unicastHostAddress(known.address);
            if (host.isNull()) {
                continue;
            }
            for (const NicAddress& entry : nic.addresses) {
                if (entry.ip.isNull() || entry.ip.protocol() != host.protocol() || !validPrefix(entry)) {
                    continue;
                }
                if (isIpv4(host)) {
                    if (!host.isInSubnet(entry.ip, entry.prefixLength)) {
                        continue;
                    }
                    const QHostAddress broadcast = directedBroadcast(entry);
                    if (host == broadcast || host == entry.ip ||
                            claimedByOtherInterface(host, entry.prefixLength, nics, nic.name, os)) {
                        continue;
                    }
                    hostSeenHere = true;
                    addTarget(targets, host, known.basePort, nic, entry.ip);
                    if (!broadcast.isNull() &&
                            !claimedByOtherInterface(broadcast, entry.prefixLength, nics, nic.name, os)) {
                        addTarget(targets, broadcast, 0, nic, entry.ip);
                    }
                }
                else if (isLinkLocal6(host)) {
                    // A link-local host address is only usable on the interface its scope names;
                    // without a scope the interface is unknown, so it is skipped
                    if (host.scopeId().isEmpty() || linkLocal.isNull() || !isLinkLocal6(entry.ip) ||
                            (host.scopeId() != nic.name && host.scopeId() != linkLocal.scopeId())) {
                        continue;
                    }
                    QHostAddress scoped = host;
                    scoped.setScopeId(linkLocal.scopeId());
                    hostSeenHere = true;
                    addTarget(targets, scoped, known.basePort, nic, linkLocal);
                }
                else {
                    // Unique-local: inside this interface's prefix, with this interface's scope
                    // (never one the stored address carried from elsewhere)
                    if (isLinkLocal6(entry.ip) || !host.isInSubnet(entry.ip, entry.prefixLength) || host == entry.ip ||
                            claimedByOtherInterface(host, entry.prefixLength, nics, nic.name, os)) {
                        continue;
                    }
                    QHostAddress scoped = host;
                    scoped.setScopeId(nic.name);
                    hostSeenHere = true;
                    addTarget(targets, scoped, known.basePort, nic, entry.ip);
                }
            }
        }

        // IPv6 all-nodes multicast only on the interface(s) where the host was seen
        if (hostSeenHere && !linkLocal.isNull()) {
            QHostAddress allNodes(QStringLiteral("ff02::1"));
            allNodes.setScopeId(linkLocal.scopeId());
            addTarget(targets, allNodes, 0, nic, linkLocal);
        }
    }
    return targets;
}

WakePlan::Nic WakePlan::toNic(const QString& name,
                              int index,
                              QNetworkInterface::InterfaceFlags flags,
                              QNetworkInterface::InterfaceType type,
                              const QList<QNetworkAddressEntry>& entries)
{
    Nic nic;
    nic.name = name;
    nic.index = index;
    nic.up = flags.testFlag(QNetworkInterface::IsUp) && flags.testFlag(QNetworkInterface::IsRunning);
    nic.loopback = flags.testFlag(QNetworkInterface::IsLoopBack);
    nic.pointToPoint = flags.testFlag(QNetworkInterface::IsPointToPoint);
    nic.canBroadcast = flags.testFlag(QNetworkInterface::CanBroadcast);
    switch (type) {
    case QNetworkInterface::Ethernet:
        nic.kind = Kind::Ethernet;
        break;
    case QNetworkInterface::Wifi:
        nic.kind = Kind::Wifi;
        break;
    default:
        nic.kind = Kind::Other;
        break;
    }
    for (const QNetworkAddressEntry& e : entries) {
        nic.addresses.append({e.ip(), e.prefixLength(), e.broadcast()});
    }
    return nic;
}

QList<WakePlan::Nic> WakePlan::systemInterfaces()
{
    QList<Nic> nics;
    const auto all = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface& qnic : all) {
        nics.append(toNic(qnic.name(), qnic.index(), qnic.flags(), qnic.type(), qnic.addressEntries()));
    }
    return nics;
}

QList<WakePlan::BindOption> WakePlan::bindOptions(const Target& target, Os os)
{
    const bool v4 = isIpv4(target.address);
    if (!v4 && !isIpv6(target.address)) {
        return {};
    }
    const quint32 index = target.nicIndex > 0 ? static_cast<quint32>(target.nicIndex) : 0u;
    switch (os) {
    case Os::MacOS:
        if (index == 0) {
            return {};
        }
        return {BindOption {v4 ? BindOption::Type::BoundIf4 : BindOption::Type::BoundIf6, index, {}}};
    case Os::Linux: {
        const QByteArray name = target.nic.toUtf8();
        // IFNAMSIZ is 16 including the terminator
        if (name.isEmpty() || name.size() >= 16 || name.contains('\0')) {
            return {};
        }
        return {BindOption {BindOption::Type::BindToDevice, 0u, name}};
    }
    case Os::Windows:
        if (index == 0) {
            return {};
        }
        return {BindOption {v4 ? BindOption::Type::UnicastIf4 : BindOption::Type::UnicastIf6, index, {}}};
    case Os::Other:
        break;
    }
    return {};
}

bool WakePlan::applyBindOption(qintptr socketDescriptor, const BindOption& option)
{
    if (socketDescriptor < 0) {
        return false;
    }
    switch (option.type) {
    case BindOption::Type::BoundIf4:
#if defined(Q_OS_DARWIN)
    {
        const unsigned int index = option.index;
        return ::setsockopt(static_cast<int>(socketDescriptor), IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index)) == 0;
    }
#else
        return false;
#endif
    case BindOption::Type::BoundIf6:
#if defined(Q_OS_DARWIN)
    {
        const unsigned int index = option.index;
        return ::setsockopt(static_cast<int>(socketDescriptor), IPPROTO_IPV6, IPV6_BOUND_IF, &index, sizeof(index)) == 0;
    }
#else
        return false;
#endif
    case BindOption::Type::BindToDevice:
#if defined(Q_OS_LINUX)
        return ::setsockopt(static_cast<int>(socketDescriptor), SOL_SOCKET, SO_BINDTODEVICE,
                            option.name.constData(), static_cast<socklen_t>(option.name.size())) == 0;
#else
        return false;
#endif
    case BindOption::Type::UnicastIf4:
#if defined(Q_OS_WIN)
    {
        // IP_UNICAST_IF takes the index in network byte order
        const DWORD index = htonl(option.index);
        return ::setsockopt(static_cast<SOCKET>(socketDescriptor), IPPROTO_IP, IP_UNICAST_IF,
                            reinterpret_cast<const char*>(&index), sizeof(index)) == 0;
    }
#else
        return false;
#endif
    case BindOption::Type::UnicastIf6:
#if defined(Q_OS_WIN)
    {
        const DWORD index = option.index;
        return ::setsockopt(static_cast<SOCKET>(socketDescriptor), IPPROTO_IPV6, IPV6_UNICAST_IF,
                            reinterpret_cast<const char*>(&index), sizeof(index)) == 0;
    }
#else
        return false;
#endif
    }
    return false;
}

bool WakePlan::bindToPlannedInterface(qintptr socketDescriptor, const Target& target, Os os, const BindOptionApplier& apply)
{
    if (socketDescriptor < 0 || !apply) {
        return false;
    }
    const QList<BindOption> options = bindOptions(target, os);
    if (options.isEmpty()) {
        return false;
    }
    for (const BindOption& option : options) {
        if (!apply(socketDescriptor, option)) {
            return false;
        }
    }
    return true;
}
