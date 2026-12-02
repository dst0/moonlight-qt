#include "wakeplan.h"

#include "lanpolicy.h"

#include <QNetworkInterface>

namespace {

// Interface name prefixes that are never a physical LAN: VPN and tunnel devices (utun, tun,
// tap, ipsec, ppp, wg, gif, stf, zt, tailscale), AirDrop/low-latency WLAN (awdl, llw), bridges
// and virtual switches (bridge, br-, virbr, docker, veth, vmnet, vmenet, vboxnet) and the
// Wi-Fi access point and Apple internal interfaces (ap, anpi).
const char* const kVirtualPrefixes[] = {
    "utun", "tun", "tap", "ipsec", "ppp", "wg", "gif", "stf", "zt", "tailscale",
    "awdl", "llw",
    "bridge", "br-", "virbr", "docker", "veth", "vmnet", "vmenet", "vboxnet",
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

QHostAddress directedBroadcast(const WakePlan::NicAddress& entry)
{
    if (!entry.broadcast.isNull() && isIpv4(entry.broadcast)) {
        return entry.broadcast;
    }
    if (entry.prefixLength < 1 || entry.prefixLength > 30) {
        return QHostAddress(); // /31 and /32 have no broadcast address
    }
    const quint32 mask = 0xFFFFFFFFu << (32 - entry.prefixLength);
    return QHostAddress((entry.ip.toIPv4Address() & mask) | ~mask);
}

void addTarget(QList<WakePlan::Target>& targets, const QHostAddress& address, quint16 basePort, const QString& nic)
{
    // Defense in depth: every target must still be a LAN wake target, and never the limited
    // broadcast address
    if (address.isNull() || address == QHostAddress(QHostAddress::Broadcast) ||
            !LanPolicy::isPermittedWakeTarget(address)) {
        return;
    }
    for (WakePlan::Target& t : targets) {
        if (t.address == address && t.address.scopeId() == address.scopeId()) {
            if (t.basePort == 0) {
                t.basePort = basePort;
            }
            return;
        }
    }
    targets.append({address, basePort, nic});
}

} // namespace

bool WakePlan::isPhysicalLanInterface(const Nic& nic)
{
    if (!nic.up || nic.loopback || nic.pointToPoint || !nic.canBroadcast || nic.name.isEmpty()) {
        return false;
    }
    const QString name = nic.name.toLower();
    for (const char* prefix : kVirtualPrefixes) {
        if (name.startsWith(QLatin1String(prefix))) {
            return false;
        }
    }
    return true;
}

QList<WakePlan::Target> WakePlan::planTargets(const QList<Nic>& nics, const QList<HostAddress>& hostAddresses)
{
    QList<Target> targets;
    for (const Nic& nic : nics) {
        if (!isPhysicalLanInterface(nic)) {
            continue;
        }

        bool hostSeenHere = false;
        QString linkLocalScope;
        for (const NicAddress& entry : nic.addresses) {
            if (isIpv6(entry.ip) && entry.ip.isInSubnet(QHostAddress(QStringLiteral("fe80::")), 10)) {
                linkLocalScope = entry.ip.scopeId().isEmpty() ? nic.name : entry.ip.scopeId();
            }
        }

        for (const HostAddress& known : hostAddresses) {
            const QHostAddress host = unicastHostAddress(known.address);
            if (host.isNull()) {
                continue;
            }
            for (const NicAddress& entry : nic.addresses) {
                if (entry.ip.isNull() || entry.ip.protocol() != host.protocol() || entry.prefixLength < 0) {
                    continue;
                }
                if (isIpv4(host)) {
                    if (entry.prefixLength < 1 || entry.prefixLength > 32 || !host.isInSubnet(entry.ip, entry.prefixLength)) {
                        continue;
                    }
                    const QHostAddress broadcast = directedBroadcast(entry);
                    if (host == broadcast) {
                        continue;
                    }
                    hostSeenHere = true;
                    addTarget(targets, host, known.basePort, nic.name);
                    if (!broadcast.isNull()) {
                        addTarget(targets, broadcast, 0, nic.name);
                    }
                }
                else {
                    const bool linkLocal = host.isInSubnet(QHostAddress(QStringLiteral("fe80::")), 10);
                    QHostAddress scoped = host;
                    if (linkLocal) {
                        // A link-local host address is only usable on the interface its scope names;
                        // without a scope the interface is unknown, so it is skipped
                        if (host.scopeId().isEmpty() ||
                                (host.scopeId() != nic.name && host.scopeId() != entry.ip.scopeId())) {
                            continue;
                        }
                        if (!entry.ip.isInSubnet(QHostAddress(QStringLiteral("fe80::")), 10)) {
                            continue;
                        }
                        scoped.setScopeId(linkLocalScope.isEmpty() ? nic.name : linkLocalScope);
                    }
                    else if (entry.prefixLength < 1 || entry.prefixLength > 128 ||
                             !host.isInSubnet(entry.ip, entry.prefixLength)) {
                        continue;
                    }
                    hostSeenHere = true;
                    addTarget(targets, scoped, known.basePort, nic.name);
                }
            }
        }

        // IPv6 all-nodes multicast only on the interface(s) where the host was seen
        if (hostSeenHere && !linkLocalScope.isEmpty()) {
            QHostAddress allNodes(QStringLiteral("ff02::1"));
            allNodes.setScopeId(linkLocalScope);
            addTarget(targets, allNodes, 0, nic.name);
        }
    }
    return targets;
}

QList<WakePlan::Nic> WakePlan::systemInterfaces()
{
    QList<Nic> nics;
    const auto all = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface& qnic : all) {
        Nic nic;
        nic.name = qnic.name();
        const auto flags = qnic.flags();
        nic.up = (flags & QNetworkInterface::IsUp) && (flags & QNetworkInterface::IsRunning);
        nic.loopback = flags & QNetworkInterface::IsLoopBack;
        nic.pointToPoint = flags & QNetworkInterface::IsPointToPoint;
        nic.canBroadcast = flags & QNetworkInterface::CanBroadcast;
        const auto entries = qnic.addressEntries();
        for (const QNetworkAddressEntry& e : entries) {
            nic.addresses.append({e.ip(), e.prefixLength(), e.broadcast()});
        }
        nics.append(nic);
    }
    return nics;
}
