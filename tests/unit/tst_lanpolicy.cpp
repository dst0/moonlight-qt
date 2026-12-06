#include <QtTest>

#include "backend/lanpolicy.h"
#include "backend/wakeplan.h"

#include <QNetworkAddressEntry>
#include <QNetworkInterface>
#include <QUdpSocket>
#include "tests.h"

namespace {

using WakePlan::Kind;
using WakePlan::Os;

QHostAddress scoped(const char* address, const char* scope)
{
    QHostAddress a(QString::fromLatin1(address));
    a.setScopeId(QString::fromLatin1(scope));
    return a;
}

WakePlan::Nic nic(const char* name, bool up, bool p2p, bool broadcast, QList<WakePlan::NicAddress> addresses,
                  Kind kind = Kind::Ethernet, int index = 0)
{
    WakePlan::Nic n;
    n.name = QString::fromLatin1(name);
    n.index = index;
    n.kind = kind;
    n.up = up;
    n.pointToPoint = p2p;
    n.canBroadcast = broadcast;
    n.loopback = n.name.startsWith(QLatin1String("lo"));
    n.addresses = std::move(addresses);
    return n;
}

WakePlan::NicAddress v4(const char* ip, int prefix, const char* broadcast = nullptr)
{
    return {QHostAddress(QString::fromLatin1(ip)), prefix,
            broadcast ? QHostAddress(QString::fromLatin1(broadcast)) : QHostAddress()};
}

WakePlan::NicAddress v6(const QHostAddress& ip, int prefix)
{
    return {ip, prefix, QHostAddress()};
}

// The interfaces of a Mac on a home LAN (en0) with Wi-Fi Direct/AirDrop (awdl0, llw0),
// several VPN tunnels (utun0-4, one of them a WireGuard 10.99.0.0/24 subnet that even claims
// broadcast), a Linux-style wg0, ZeroTier (feth, which macOS reports as broadcast Ethernet),
// a Parallels host-only NIC (vnic0), a bridge, a second physical LAN without the host (en5),
// a down interface, a point-to-point and a non-broadcast NIC and loopback. Kinds are what
// QNetworkInterface reports on macOS (utun/bridge: Unknown, awdl/llw: Wi-Fi, feth/vnic: Ethernet).
QList<WakePlan::Nic> fakeInterfaces()
{
    QList<WakePlan::Nic> nics {
        nic("lo0", true, false, false, {v4("127.0.0.1", 8), v6(QHostAddress(QStringLiteral("::1")), 128)}, Kind::Other),
        nic("en0", true, false, true, {v4("192.168.20.10", 24, "192.168.20.255"),
                                       v6(scoped("fe80::10", "en0"), 64),
                                       v6(QHostAddress(QStringLiteral("fd00:8::10")), 64)}, Kind::Wifi),
        nic("en5", true, false, true, {v4("192.168.50.2", 24, "192.168.50.255"), v6(scoped("fe80::5", "en5"), 64)}),
        nic("awdl0", true, false, true, {v6(scoped("fe80::a", "awdl0"), 64)}, Kind::Wifi),
        nic("llw0", true, false, true, {v6(scoped("fe80::b", "llw0"), 64)}, Kind::Wifi),
        nic("utun0", true, true, false, {v6(scoped("fe80::c0", "utun0"), 64)}, Kind::Other),
        nic("utun2", true, true, false, {v6(scoped("fe80::c2", "utun2"), 64)}, Kind::Other),
        nic("utun3", true, false, true, {v4("10.99.0.2", 24, "10.99.0.255"), v6(scoped("fe80::c3", "utun3"), 64)}),
        nic("utun4", true, true, false, {v4("10.8.0.6", 32), v6(scoped("fe80::c4", "utun4"), 64)}, Kind::Other),
        nic("wg0", true, false, true, {v4("10.66.0.2", 24, "10.66.0.255")}),
        nic("feth3086", true, false, true, {v4("10.147.17.5", 24, "10.147.17.255"), v6(scoped("fe80::f", "feth3086"), 64)}),
        nic("vnic0", true, false, true, {v4("10.211.55.2", 24, "10.211.55.255")}),
        nic("bridge0", true, false, true, {v4("192.168.2.1", 24, "192.168.2.255")}, Kind::Other),
        nic("en7", false, false, true, {v4("192.168.9.5", 24, "192.168.9.255")}),
        nic("en9", true, true, true, {v4("192.168.70.2", 24, "192.168.70.255")}),
        nic("en10", true, false, false, {v4("192.168.71.2", 24, "192.168.71.255")}),
    };
    for (int i = 0; i < nics.size(); ++i) {
        nics[i].index = i + 1;
    }
    return nics;
}

WakePlan::WindowsIfRow winRow(const char* description, quint32 type = WakePlan::kIfTypeEthernetCsmacd,
                              bool hardware = true, bool connector = true,
                              quint32 tunnel = WakePlan::kTunnelTypeNone, const char* alias = "Ethernet")
{
    WakePlan::WindowsIfRow r;
    r.present = true;
    r.hardwareInterface = hardware;
    r.connectorPresent = connector;
    r.type = type;
    r.tunnelType = tunnel;
    r.description = QString::fromLatin1(description);
    r.alias = QString::fromLatin1(alias);
    return r;
}

WakePlan::Nic winNic(const char* name, int index, const WakePlan::WindowsIfRow& row, QList<WakePlan::NicAddress> addresses,
                     Kind kind = Kind::Ethernet)
{
    WakePlan::Nic n = nic(name, true, false, true, std::move(addresses), kind, index);
    n.windows = row;
    return n;
}

QStringList describe(const QList<WakePlan::Target>& targets)
{
    QStringList out;
    for (const WakePlan::Target& t : targets) {
        out.append(QStringLiteral("%1/%2/%3").arg(t.address.toString()).arg(t.basePort).arg(t.nic));
    }
    out.sort();
    return out;
}

QList<WakePlan::Target> plan(const QList<WakePlan::Nic>& nics, const QList<WakePlan::HostAddress>& host, Os os = Os::MacOS)
{
    return WakePlan::planTargets(nics, host, os);
}

QList<WakePlan::HostAddress> at(const char* address, quint16 port = 47989)
{
    return {{QHostAddress(QString::fromLatin1(address)), port}};
}

} // namespace

class TestLanPolicy : public QObject
{
    Q_OBJECT

private slots:
    void connectionTargets_data()
    {
        QTest::addColumn<QString>("address");
        QTest::addColumn<bool>("permitted");
        for (const char* address : {"10.0.0.1", "172.16.0.1", "172.31.255.254", "192.168.10.20",
                                    "169.254.1.2", "127.0.0.1", "::1", "fe80::1%en0", "fd12::1",
                                    "::ffff:192.168.10.30", "::ffff:127.0.0.1"}) {
            QTest::newRow(address) << QString::fromLatin1(address) << true;
        }
        for (const char* address : {"", "localhost", "example.invalid", "0.0.0.0", "::", "8.8.8.8",
                                    "203.0.113.1", "100.64.0.1", "172.15.255.255", "172.32.0.1",
                                    "192.169.0.1", "255.255.255.255", "224.0.0.251", "ff02::1",
                                    "2001:db8::1", "2a00::1", "::ffff:8.8.8.8"}) {
            QTest::newRow(*address ? address : "empty") << QString::fromLatin1(address) << false;
        }
    }

    void connectionTargets()
    {
        QFETCH(QString, address);
        QFETCH(bool, permitted);
        QCOMPARE(LanPolicy::isPermittedConnectionTarget(QHostAddress(address)), permitted);
    }

    void wakeTargets_data()
    {
        QTest::addColumn<QString>("address");
        QTest::addColumn<bool>("permitted");

        // RFC 1918 private IPv4, including range boundaries
        QTest::newRow("10/8 low") << "10.0.0.0" << true;
        QTest::newRow("10/8") << "10.1.2.3" << true;
        QTest::newRow("10/8 high") << "10.255.255.255" << true;
        QTest::newRow("172.16/12 low") << "172.16.0.0" << true;
        QTest::newRow("172.16/12 high") << "172.31.255.255" << true;
        QTest::newRow("below 172.16/12") << "172.15.255.255" << false;
        QTest::newRow("above 172.16/12") << "172.32.0.0" << false;
        QTest::newRow("192.168/16") << "192.168.1.10" << true;
        QTest::newRow("192.168/16 directed broadcast") << "192.168.1.255" << true;
        QTest::newRow("above 192.168/16") << "192.169.0.1" << false;
        QTest::newRow("below 192.168/16") << "192.167.255.255" << false;

        // IPv4 link-local and limited broadcast
        QTest::newRow("169.254/16") << "169.254.10.20" << true;
        QTest::newRow("outside 169.254/16") << "169.255.0.1" << false;
        QTest::newRow("limited broadcast") << "255.255.255.255" << true;

        // Public and special IPv4
        QTest::newRow("public 8.8.8.8") << "8.8.8.8" << false;
        QTest::newRow("public 1.1.1.1") << "1.1.1.1" << false;
        QTest::newRow("public 203.0.113.7") << "203.0.113.7" << false;
        QTest::newRow("CGNAT 100.64/10") << "100.64.0.1" << false;
        QTest::newRow("loopback") << "127.0.0.1" << false;
        QTest::newRow("unspecified v4") << "0.0.0.0" << false;
        QTest::newRow("mDNS multicast v4") << "224.0.0.251" << false;
        QTest::newRow("public directed broadcast") << "203.0.113.255" << false;

        // IPv6 link-local, ULA, link-local multicast
        QTest::newRow("fe80::/10") << "fe80::1" << true;
        QTest::newRow("fe80::/10 scoped") << "fe80::1c2b:3cff:fe4d:5e6f%en0" << true;
        QTest::newRow("febf (still fe80::/10)") << "febf::1" << true;
        QTest::newRow("ULA fc00::/7 low") << "fc00::1" << true;
        QTest::newRow("ULA fd00::/8") << "fd12:3456:789a::1" << true;
        QTest::newRow("all-nodes ff02::1") << "ff02::1" << true;
        QTest::newRow("all-nodes ff02::1 scoped") << "ff02::1%en0" << true;

        // Global, loopback and other IPv6
        QTest::newRow("global 2001:db8::1") << "2001:db8::1" << false;
        QTest::newRow("global 2a00:1450::1") << "2a00:1450:4001::1" << false;
        QTest::newRow("loopback v6") << "::1" << false;
        QTest::newRow("unspecified v6") << "::" << false;
        QTest::newRow("deprecated site-local fec0::/10") << "fec0::1" << false;
        QTest::newRow("site-local multicast ff05::1") << "ff05::1" << false;
        QTest::newRow("global multicast ff0e::1") << "ff0e::1" << false;
        QTest::newRow("just above ULA fe00::") << "fe00::1" << false;

        // IPv4-mapped IPv6 is judged by its IPv4 address
        QTest::newRow("mapped private") << "::ffff:192.168.1.5" << true;
        QTest::newRow("mapped public") << "::ffff:8.8.8.8" << false;
    }

    void wakeTargets()
    {
        QFETCH(QString, address);
        QFETCH(bool, permitted);

        QHostAddress parsed;
        QVERIFY2(parsed.setAddress(address), qPrintable(address));
        QCOMPARE(LanPolicy::isPermittedWakeTarget(parsed), permitted);
    }

    void nullAddressIsRefused()
    {
        QVERIFY(!LanPolicy::isPermittedWakeTarget(QHostAddress()));
    }

    void specialAddressEnums()
    {
        QVERIFY(LanPolicy::isPermittedWakeTarget(QHostAddress(QHostAddress::Broadcast)));
        QVERIFY(!LanPolicy::isPermittedWakeTarget(QHostAddress(QHostAddress::LocalHost)));
        QVERIFY(!LanPolicy::isPermittedWakeTarget(QHostAddress(QHostAddress::LocalHostIPv6)));
        QVERIFY(!LanPolicy::isPermittedWakeTarget(QHostAddress(QHostAddress::Any)));
        QVERIFY(!LanPolicy::isPermittedWakeTarget(QHostAddress(QHostAddress::AnyIPv4)));
        QVERIFY(!LanPolicy::isPermittedWakeTarget(QHostAddress(QHostAddress::AnyIPv6)));
    }

    void wakeInterfacesArePhysicalLanOnly()
    {
        QStringList physical;
        for (const WakePlan::Nic& n : fakeInterfaces()) {
            if (WakePlan::isPhysicalLanInterface(n, Os::MacOS)) {
                physical.append(n.name);
            }
        }
        // utun3, wg0, feth (ZeroTier) and vnic0 (Parallels) claim broadcast Ethernet and are not
        // point-to-point: the macOS allowlist (en<digits>) excludes them
        QCOMPARE(physical, (QStringList{QStringLiteral("en0"), QStringLiteral("en5")}));
        for (const char* name : {"tun0", "tap1", "ipsec0", "ppp0", "wg1", "gif0", "stf0", "awdl1", "llw1",
                                 "bridge100", "utun9", "UTUN1", "zt0", "feth0", "feth3086", "vnic0", "vnic1",
                                 "tailscale0", "vmnet8", "docker0", "ap1", "anpi0", "eth0", "en", "en0a", "en1.5"}) {
            QVERIFY2(!WakePlan::isPhysicalLanInterface(nic(name, true, false, true, {v4("192.168.1.2", 24)}), Os::MacOS), name);
        }
        QVERIFY(WakePlan::isPhysicalLanInterface(nic("en1", true, false, true, {}), Os::MacOS));
        QVERIFY(WakePlan::isPhysicalLanInterface(nic("en12", true, false, true, {}, Kind::Wifi), Os::MacOS));
        // Type must be Ethernet or Wi-Fi on every OS
        for (Os os : {Os::MacOS, Os::Linux, Os::Windows, Os::Other}) {
            QVERIFY(!WakePlan::isPhysicalLanInterface(nic("en1", true, false, true, {}, Kind::Other), os));
        }
        // Linux: eth*, en*, wl* only, and still not the virtual names
        for (const char* name : {"eth0", "enp3s0", "eno1", "enx00e04c680001", "wlan0", "wlp2s0"}) {
            QVERIFY2(WakePlan::isPhysicalLanInterface(nic(name, true, false, true, {}), Os::Linux), name);
        }
        for (const char* name : {"lan0", "docker0", "virbr0", "zt7nnig26", "wg0", "tun0", "br-1a2b", "veth12", "vnic0"}) {
            QVERIFY2(!WakePlan::isPhysicalLanInterface(nic(name, true, false, true, {}), Os::Linux), name);
        }
        // Windows: Qt's ethernet_<n>/wireless_<n> names plus a GetIfEntry2 row of a physical
        // adapter (see wakeWindowsNeedsAPhysicalAdapterRow); no row, no wake
        QVERIFY(WakePlan::isPhysicalLanInterface(winNic("ethernet_32769", 7, winRow("Intel(R) Ethernet Connection I219-V"), {}), Os::Windows));
        QVERIFY(!WakePlan::isPhysicalLanInterface(nic("ethernet_32769", true, false, true, {}), Os::Windows));
        QVERIFY(!WakePlan::isPhysicalLanInterface(winNic("tunnel_32512", 9, winRow("Intel(R) Ethernet Connection I219-V"), {}), Os::Windows));
        // Unsupported platforms never qualify (fail closed)
        QVERIFY(!WakePlan::isPhysicalLanInterface(nic("en0", true, false, true, {}), Os::Other));
        QVERIFY(!WakePlan::isPhysicalLanInterface(nic("eth0", true, false, true, {}), Os::Other));
    }

    void wakeWindowsNeedsAPhysicalAdapterRow()
    {
        using WakePlan::windowsRowQualifies;
        // Physical adapters
        QVERIFY(windowsRowQualifies(winRow("Intel(R) Ethernet Connection (7) I219-V")));
        QVERIFY(windowsRowQualifies(winRow("Realtek PCIe GbE Family Controller")));
        QVERIFY(windowsRowQualifies(winRow("Intel(R) Wi-Fi 6 AX201 160MHz", WakePlan::kIfTypeIeee80211, true, true,
                                           WakePlan::kTunnelTypeNone, "Wi-Fi")));
        // What Windows reports for virtual adapters (Qt calls all of these ethernet_<n>)
        QVERIFY(!windowsRowQualifies(winRow("TAP-Windows Adapter V9", 6, false, true, 0, "OpenVPN TAP")));
        QVERIFY(!windowsRowQualifies(winRow("WireGuard Tunnel", 53, false, true, 0, "wg0")));
        QVERIFY(!windowsRowQualifies(winRow("Wintun Userspace Tunnel", 53, false, true, 0, "OpenVPN Wintun")));
        QVERIFY(!windowsRowQualifies(winRow("ZeroTier Virtual Port", 6, false, true, 0, "ZeroTier One [8056c2e21c000001]")));
        QVERIFY(!windowsRowQualifies(winRow("Hyper-V Virtual Ethernet Adapter", 6, false, true, 0, "vEthernet (Default Switch)")));
        QVERIFY(!windowsRowQualifies(winRow("VMware Virtual Ethernet Adapter for VMnet8", 6, false, true, 0, "VMware Network Adapter VMnet8")));
        QVERIFY(!windowsRowQualifies(winRow("VirtualBox Host-Only Ethernet Adapter", 6, false, true, 0, "Ethernet 3")));
        QVERIFY(!windowsRowQualifies(winRow("Npcap Loopback Adapter", 6, false, true, 0, "Npcap Loopback Adapter")));
        QVERIFY(!windowsRowQualifies(winRow("Microsoft Teredo Tunneling Adapter", 131, false, false, 14, "Teredo")));
        // Each flag on its own disqualifies
        QVERIFY(!windowsRowQualifies(winRow("Intel(R) Ethernet Connection I219-V", 6, false, true)));
        QVERIFY(!windowsRowQualifies(winRow("Intel(R) Ethernet Connection I219-V", 6, true, false)));
        QVERIFY(!windowsRowQualifies(winRow("Intel(R) Ethernet Connection I219-V", 53, true, true)));
        QVERIFY(!windowsRowQualifies(winRow("Intel(R) Ethernet Connection I219-V", 6, true, true, 2)));
        WakePlan::WindowsIfRow missing = winRow("Intel(R) Ethernet Connection I219-V");
        missing.present = false;
        QVERIFY(!windowsRowQualifies(missing));
        // Second check: the description/alias denylist catches virtual adapters even when they
        // claim hardware Ethernet with a connector
        for (const char* desc : {"TAP-Windows Adapter V9", "Wintun Userspace Tunnel", "WireGuard Tunnel",
                                 "ZeroTier Virtual Port", "Hyper-V Virtual Ethernet Adapter",
                                 "VMware Virtual Ethernet Adapter for VMnet1", "VirtualBox Host-Only Ethernet Adapter",
                                 "Npcap Loopback Adapter", "Tailscale Tunnel", "Bluetooth Device (Personal Area Network)"}) {
            QVERIFY2(!windowsRowQualifies(winRow(desc)), desc);
        }
        QVERIFY(!windowsRowQualifies(winRow("Intel(R) Ethernet Connection I219-V", 6, true, true, 0, "vEthernet (WSL)")));

        // Planned with Qt's names: only the physical NIC gets packets
        const QList<WakePlan::Nic> nics {
            winNic("ethernet_32769", 7, winRow("Intel(R) Ethernet Connection I219-V"),
                   {v4("192.168.20.10", 24, "192.168.20.255"), v6(scoped("fe80::10", "ethernet_32769"), 64)}),
            winNic("ethernet_32770", 12, winRow("TAP-Windows Adapter V9", 6, false, true, 0, "OpenVPN TAP"),
                   {v4("10.8.0.2", 24, "10.8.0.255")}),
            winNic("ethernet_32771", 15, winRow("Hyper-V Virtual Ethernet Adapter", 6, false, true, 0, "vEthernet (Default Switch)"),
                   {v4("172.20.0.1", 20, "172.20.15.255")}),
            winNic("ethernet_32772", 18, winRow("ZeroTier Virtual Port", 6, false, true, 0, "ZeroTier One"),
                   {v4("10.147.17.5", 24, "10.147.17.255")}),
            winNic("wireless_32768", 5, winRow("Intel(R) Wi-Fi 6 AX201 160MHz", 71, true, true, 0, "Wi-Fi"),
                   {v4("192.168.50.3", 24, "192.168.50.255")}, Kind::Wifi),
        };
        for (const char* a : {"10.8.0.9", "172.20.0.5", "10.147.17.20"}) {
            QVERIFY2(plan(nics, at(a), Os::Windows).isEmpty(), a);
        }
        const auto targets = plan(nics, at("192.168.20.64"), Os::Windows);
        QCOMPARE(describe(targets),
                 (QStringList{QStringLiteral("192.168.20.255/0/ethernet_32769"),
                              QStringLiteral("192.168.20.64/47989/ethernet_32769"),
                              QStringLiteral("ff02::1%ethernet_32769/0/ethernet_32769")}));
        for (const WakePlan::Target& t : targets) {
            QCOMPARE(t.nicIndex, 7);
        }
        QCOMPARE(describe(plan(nics, at("192.168.50.9"), Os::Windows)),
                 (QStringList{QStringLiteral("192.168.50.255/0/wireless_32768"), QStringLiteral("192.168.50.9/47989/wireless_32768")}));
    }

    void wakeExplainsWhyNoTargetsWereFound()
    {
        QVERIFY(WakePlan::rejectionReason(nic("en5", true, false, true, {}), Os::MacOS).isEmpty());
        QVERIFY(WakePlan::rejectionReason(nic("br0", true, false, true, {}), Os::Linux).contains(QStringLiteral("bridges and bonds")));
        QVERIFY(WakePlan::rejectionReason(nic("bond0", true, false, true, {}), Os::Linux).contains(QStringLiteral("bridges and bonds")));
        QVERIFY(WakePlan::rejectionReason(nic("eth0", true, false, true, {}), Os::Other).contains(QStringLiteral("unsupported platform")));
        QCOMPARE(WakePlan::rejectionReason(nic("utun6", true, true, false, {}, Kind::Other), Os::MacOS), QStringLiteral("point-to-point"));
        QCOMPARE(WakePlan::rejectionReason(nic("en7", false, false, true, {}), Os::MacOS), QStringLiteral("down or not running"));
        QCOMPARE(WakePlan::rejectionReason(nic("feth1", true, false, true, {}), Os::MacOS), QStringLiteral("name is not en<n>"));
        QVERIFY(WakePlan::rejectionReason(winNic("ethernet_32770", 12, winRow("TAP-Windows Adapter V9", 6, false, true, 0, "OpenVPN TAP"), {}),
                                          Os::Windows).contains(QStringLiteral("TAP-Windows")));
        QVERIFY(WakePlan::rejectionReason(nic("ethernet_32770", true, false, true, {}, Kind::Ethernet, 12), Os::Windows)
                    .contains(QStringLiteral("no GetIfEntry2 row for interface index 12")));
        const QStringList lines = WakePlan::explainInterfaces(fakeInterfaces(), Os::MacOS);
        QCOMPARE(lines.size(), fakeInterfaces().size());
        QVERIFY(lines.contains(QStringLiteral("en0: LAN interface")));
        QVERIFY(lines.contains(QStringLiteral("utun0: point-to-point")));
        QVERIFY(lines.contains(QStringLiteral("feth3086: name is not en<n>")));
    }

    void wakeInterfaceFlagsMapFromQt()
    {
        auto entry = [](const char* ip, int prefix, const char* broadcast) {
            QNetworkAddressEntry e;
            e.setIp(QHostAddress(QString::fromLatin1(ip)));
            e.setPrefixLength(prefix);
            if (broadcast) {
                e.setBroadcast(QHostAddress(QString::fromLatin1(broadcast)));
            }
            return e;
        };
        const QNetworkInterface::InterfaceFlags lan = QNetworkInterface::IsUp | QNetworkInterface::IsRunning |
                                                       QNetworkInterface::CanBroadcast | QNetworkInterface::CanMulticast;
        WakePlan::Nic n = WakePlan::toNic(QStringLiteral("en5"), 10, lan, QNetworkInterface::Ethernet,
                                          {entry("192.168.20.234", 24, "192.168.20.255")});
        QCOMPARE(n.name, QStringLiteral("en5"));
        QCOMPARE(n.index, 10);
        QVERIFY(n.up && n.canBroadcast && !n.pointToPoint && !n.loopback);
        QCOMPARE(n.kind, Kind::Ethernet);
        QCOMPARE(n.addresses.size(), 1);
        QCOMPARE(n.addresses[0].ip, QHostAddress(QStringLiteral("192.168.20.234")));
        QCOMPARE(n.addresses[0].prefixLength, 24);
        QCOMPARE(n.addresses[0].broadcast, QHostAddress(QStringLiteral("192.168.20.255")));
        QVERIFY(WakePlan::isPhysicalLanInterface(n, Os::MacOS));

        // Up but not running (cable out, Wi-Fi off): not usable
        n = WakePlan::toNic(QStringLiteral("en5"), 10, QNetworkInterface::IsUp | QNetworkInterface::CanBroadcast,
                            QNetworkInterface::Ethernet, {});
        QVERIFY(!n.up);
        QVERIFY(!WakePlan::isPhysicalLanInterface(n, Os::MacOS));
        QVERIFY(plan({n}, at("192.168.20.64")).isEmpty());

        QCOMPARE(WakePlan::toNic(QStringLiteral("en0"), 12, lan, QNetworkInterface::Wifi, {}).kind, Kind::Wifi);
        QCOMPARE(WakePlan::toNic(QStringLiteral("utun6"), 23, lan, QNetworkInterface::Unknown, {}).kind, Kind::Other);
        QCOMPARE(WakePlan::toNic(QStringLiteral("x"), 1, lan, QNetworkInterface::Virtual, {}).kind, Kind::Other);
        QVERIFY(WakePlan::toNic(QStringLiteral("utun6"), 23, lan | QNetworkInterface::IsPointToPoint,
                                QNetworkInterface::Unknown, {}).pointToPoint);
        QVERIFY(WakePlan::toNic(QStringLiteral("lo0"), 1, lan | QNetworkInterface::IsLoopBack,
                                QNetworkInterface::Loopback, {}).loopback);
        QVERIFY(!WakePlan::toNic(QStringLiteral("en0"), 12, QNetworkInterface::IsUp | QNetworkInterface::IsRunning,
                                 QNetworkInterface::Wifi, {}).canBroadcast);
    }

    void wakeTargetsStayOnTheHostsLan()
    {
        // The live failure: the host was last seen at 192.168.20.64 (en0); it also has a public
        // address and an address in the WireGuard subnet. Only en0 gets packets: the host, the
        // 192.168.20.0/24 directed broadcast and ff02::1 on en0. No 255.255.255.255, no
        // 10.99.0.255, no ff02::1 on utun*/llw0/awdl0/feth/en5, no 192.168.50.255.
        QList<WakePlan::HostAddress> host = at("192.168.20.64");
        host.append({QHostAddress(QStringLiteral("203.0.113.5")), 47989});
        host.append({QHostAddress(QStringLiteral("10.99.0.9")), 47989});
        const QList<WakePlan::Target> targets = plan(fakeInterfaces(), host);
        QCOMPARE(describe(targets),
                 (QStringList{QStringLiteral("192.168.20.255/0/en0"),
                              QStringLiteral("192.168.20.64/47989/en0"),
                              QStringLiteral("ff02::1%en0/0/en0")}));
        // Every target carries the interface to bind to and that interface's own address
        for (const WakePlan::Target& t : targets) {
            QCOMPARE(t.nicIndex, 2);
            QCOMPARE(t.localAddress, t.address.protocol() == QAbstractSocket::IPv4Protocol
                                         ? QHostAddress(QStringLiteral("192.168.20.10"))
                                         : scoped("fe80::10", "en0"));
        }

        // Only reachable through a VPN/overlay/VM network, or only publicly: nothing at all
        for (const char* a : {"10.99.0.9", "10.66.0.9", "10.147.17.20", "10.211.55.7", "203.0.113.5"}) {
            QVERIFY2(plan(fakeInterfaces(), at(a)).isEmpty(), a);
        }
        QVERIFY(plan(fakeInterfaces(), {}).isEmpty());
        // A private address on no local subnet (another LAN, or behind a bridge/down/p2p NIC)
        for (const char* a : {"192.168.99.4", "192.168.2.20", "192.168.9.7", "192.168.70.9", "192.168.71.9"}) {
            QVERIFY2(plan(fakeInterfaces(), at(a)).isEmpty(), a);
        }
        // Stored broadcast, limited broadcast or our own address are never "the host"
        QVERIFY(plan(fakeInterfaces(), {{QHostAddress(QStringLiteral("192.168.20.255")), 47989},
                                        {QHostAddress(QStringLiteral("255.255.255.255")), 47989},
                                        {QHostAddress(QStringLiteral("192.168.20.10")), 47989}}).isEmpty());
        // IPv4-mapped IPv6 is the IPv4 address
        QCOMPARE(describe(plan(fakeInterfaces(), at("::ffff:192.168.20.64", 48989))),
                 (QStringList{QStringLiteral("192.168.20.255/0/en0"),
                              QStringLiteral("192.168.20.64/48989/en0"),
                              QStringLiteral("ff02::1%en0/0/en0")}));
    }

    void wakeIpv6StaysOnTheInterfaceWhereTheHostWasSeen()
    {
        // A scoped link-local host address selects its interface; ff02::1 goes only there
        QCOMPARE(describe(plan(fakeInterfaces(), {{scoped("fe80::64", "en5"), 47989}})),
                 (QStringList{QStringLiteral("fe80::64%en5/47989/en5"), QStringLiteral("ff02::1%en5/0/en5")}));
        // On a tunnel, overlay or AWDL scope, or without a scope: nothing
        for (const char* scope : {"utun3", "awdl0", "llw0", "feth3086", ""}) {
            QVERIFY2(plan(fakeInterfaces(), {{scoped("fe80::64", scope), 47989}}).isEmpty(), scope);
        }
        // A unique-local address inside en0's prefix gets en0's scope, never a foreign one
        for (const char* stored : {"", "utun3", "en5"}) {
            QCOMPARE(describe(plan(fakeInterfaces(), {{scoped("fd00:8::64", stored), 47989}})),
                     (QStringList{QStringLiteral("fd00:8::64%en0/47989/en0"), QStringLiteral("ff02::1%en0/0/en0")}));
        }
        const auto ula = plan(fakeInterfaces(), {{QHostAddress(QStringLiteral("fd00:8::64")), 47989}});
        for (const WakePlan::Target& t : ula) {
            QCOMPARE(t.localAddress, t.address.isMulticast() ? scoped("fe80::10", "en0")
                                                             : QHostAddress(QStringLiteral("fd00:8::10")));
        }
        QVERIFY(plan(fakeInterfaces(), {{QHostAddress(QStringLiteral("fd00:9::64")), 47989}}).isEmpty());
    }

    void wakeTargetsUseTheSubnetBroadcast()
    {
        // No broadcast reported by the OS: computed from the prefix; /31 and /32 have none
        QList<WakePlan::Nic> nics {nic("en0", true, false, true, {v4("10.1.2.3", 20)}, Kind::Ethernet, 4)};
        QCOMPARE(describe(plan(nics, at("10.1.9.9"))),
                 (QStringList{QStringLiteral("10.1.15.255/0/en0"), QStringLiteral("10.1.9.9/47989/en0")}));
        nics = {nic("en0", true, false, true, {v4("192.168.1.2", 31)}, Kind::Ethernet, 4)};
        QCOMPARE(describe(plan(nics, at("192.168.1.3"))), (QStringList{QStringLiteral("192.168.1.3/47989/en0")}));
        // XNU reports the peer as the "broadcast" of a /31: the peer is still the host, and no
        // broadcast is sent
        nics = {nic("en0", true, false, true, {v4("192.168.1.2", 31, "192.168.1.3")}, Kind::Ethernet, 4)};
        QCOMPARE(describe(plan(nics, at("192.168.1.3"))), (QStringList{QStringLiteral("192.168.1.3/47989/en0")}));
        // A wrong OS broadcast is replaced by ip | ~mask
        nics = {nic("en0", true, false, true, {v4("192.168.20.10", 24, "192.168.20.1")}, Kind::Ethernet, 4)};
        QCOMPARE(describe(plan(nics, at("192.168.20.64"))),
                 (QStringList{QStringLiteral("192.168.20.255/0/en0"), QStringLiteral("192.168.20.64/47989/en0")}));
        nics = {nic("en0", true, false, true, {v4("192.168.20.10", 24, "255.255.255.255")}, Kind::Ethernet, 4)};
        QCOMPARE(describe(plan(nics, at("192.168.20.64"))),
                 (QStringList{QStringLiteral("192.168.20.255/0/en0"), QStringLiteral("192.168.20.64/47989/en0")}));
        // Unknown (-1) or zero netmask: the subnet is unknown, so nothing is sent
        for (int prefix : {-1, 0}) {
            nics = {nic("en0", true, false, true, {v4("192.168.20.10", prefix, "192.168.20.255"),
                                                   v6(QHostAddress(QStringLiteral("fd00:8::10")), prefix)}, Kind::Ethernet, 4)};
            QVERIFY(plan(nics, at("192.168.20.64")).isEmpty());
            QVERIFY(plan(nics, at("8.8.8.8")).isEmpty());
            QVERIFY(plan(nics, at("fd00:8::64")).isEmpty());
        }
        // A public subnet on the LAN interface: refused by the LAN policy
        nics = {nic("en0", true, false, true, {v4("198.51.100.2", 24, "198.51.100.255")}, Kind::Ethernet, 4)};
        QVERIFY(plan(nics, at("198.51.100.7")).isEmpty());
        // Two known addresses on the same subnet share one broadcast target
        nics = {nic("en0", true, false, true, {v4("192.168.20.10", 24, "192.168.20.255")}, Kind::Ethernet, 4)};
        QCOMPARE(describe(plan(nics, {{QHostAddress(QStringLiteral("192.168.20.64")), 47989},
                                      {QHostAddress(QStringLiteral("192.168.20.65")), 47989}})),
                 (QStringList{QStringLiteral("192.168.20.255/0/en0"),
                              QStringLiteral("192.168.20.64/47989/en0"),
                              QStringLiteral("192.168.20.65/47989/en0")}));
    }

    void wakeSkipsAddressesAVpnClaimsMoreSpecifically()
    {
        // A 10.0.0.0/16 LAN with a WireGuard 10.0.5.0/24 (point-to-point utun), a ZeroTier
        // 10.0.6.0/24 (feth) and a VPN route covering the LAN broadcast (10.0.255.0/24): the
        // kernel would route those addresses into the tunnel, so they are not targets
        const QList<WakePlan::Nic> nics {
            nic("en0", true, false, true, {v4("10.0.0.2", 16, "10.0.255.255"), v6(scoped("fe80::2", "en0"), 64),
                                           v6(QHostAddress(QStringLiteral("fd00:aa::2")), 32)}, Kind::Ethernet, 4),
            nic("utun7", true, true, false, {v4("10.0.5.1", 24), v6(QHostAddress(QStringLiteral("fd00:aa:5::1")), 64)}, Kind::Other, 30),
            nic("feth1", true, false, true, {v4("10.0.6.1", 24, "10.0.6.255")}, Kind::Ethernet, 31),
            nic("utun8", true, true, false, {v4("10.0.255.1", 24)}, Kind::Other, 32),
        };
        for (const char* a : {"10.0.5.9", "10.0.6.9", "fd00:aa:5::9"}) {
            QVERIFY2(plan(nics, at(a)).isEmpty(), a);
        }
        // An address only the LAN covers is a target; its broadcast is not, because utun8
        // claims 10.0.255.0/24
        QCOMPARE(describe(plan(nics, at("10.0.7.9"))),
                 (QStringList{QStringLiteral("10.0.7.9/47989/en0"), QStringLiteral("ff02::1%en0/0/en0")}));
        QCOMPARE(describe(plan(nics, at("fd00:aa:7::9"))),
                 (QStringList{QStringLiteral("fd00:aa:7::9%en0/47989/en0"), QStringLiteral("ff02::1%en0/0/en0")}));
        // An equally or less specific tunnel subnet does not claim it
        const QList<WakePlan::Nic> wide {
            nic("en0", true, false, true, {v4("10.0.0.2", 24, "10.0.0.255")}, Kind::Ethernet, 4),
            nic("utun7", true, true, false, {v4("10.0.0.1", 8)}, Kind::Other, 30),
        };
        QCOMPARE(describe(plan(wide, at("10.0.0.9"))),
                 (QStringList{QStringLiteral("10.0.0.255/0/en0"), QStringLiteral("10.0.0.9/47989/en0")}));
    }

    void wakeSocketsAreBoundToThePlannedInterface()
    {
        WakePlan::Target v4target {QHostAddress(QStringLiteral("192.168.20.64")), 47989, QStringLiteral("en5"), 10,
                                   QHostAddress(QStringLiteral("192.168.20.234"))};
        WakePlan::Target v6target {scoped("ff02::1", "en5"), 0, QStringLiteral("en5"), 10, scoped("fe80::1", "en5")};
        using Opt = WakePlan::BindOption;
        QCOMPARE(WakePlan::bindOptions(v4target, Os::MacOS), (QList<Opt>{Opt {Opt::Type::BoundIf4, 10, {}}}));
        QCOMPARE(WakePlan::bindOptions(v6target, Os::MacOS), (QList<Opt>{Opt {Opt::Type::BoundIf6, 10, {}}}));
        // Linux: SO_BINDTODEVICE first, IP(V6)_UNICAST_IF as the unprivileged fallback
        QCOMPARE(WakePlan::bindOptions(v4target, Os::Linux),
                 (QList<Opt>{Opt {Opt::Type::BindToDevice, 0, QByteArray("en5")}, Opt {Opt::Type::UnicastIf4, 10, {}}}));
        QCOMPARE(WakePlan::bindOptions(v6target, Os::Linux),
                 (QList<Opt>{Opt {Opt::Type::BindToDevice, 0, QByteArray("en5")}, Opt {Opt::Type::UnicastIf6, 10, {}}}));
        QCOMPARE(WakePlan::bindOptions(v4target, Os::Windows), (QList<Opt>{Opt {Opt::Type::UnicastIf4, 10, {}}}));
        QCOMPARE(WakePlan::bindOptions(v6target, Os::Windows), (QList<Opt>{Opt {Opt::Type::UnicastIf6, 10, {}}}));
        QVERIFY(WakePlan::bindOptions(v4target, Os::Other).isEmpty());
        WakePlan::Target noIndex = v4target;
        noIndex.nicIndex = 0;
        QVERIFY(WakePlan::bindOptions(noIndex, Os::MacOS).isEmpty());
        QVERIFY(WakePlan::bindOptions(noIndex, Os::Windows).isEmpty());
        WakePlan::Target longName = v4target;
        longName.nic = QStringLiteral("averyveryverylongname0");
        QCOMPARE(WakePlan::bindOptions(longName, Os::Linux), (QList<Opt>{Opt {Opt::Type::UnicastIf4, 10, {}}}));
        longName.nicIndex = 0;
        QVERIFY(WakePlan::bindOptions(longName, Os::Linux).isEmpty());
        QCOMPARE(WakePlan::bindOptions(noIndex, Os::Linux), (QList<Opt>{Opt {Opt::Type::BindToDevice, 0, QByteArray("en5")}}));

        // bindToPlannedInterface() applies every option to the socket and fails closed
        QList<QPair<qintptr, Opt>> applied;
        auto record = [&applied](bool result) {
            return [&applied, result](qintptr fd, const Opt& o) {
                applied.append({fd, o});
                return result;
            };
        };
        QVERIFY(WakePlan::bindToPlannedInterface(42, v4target, Os::MacOS, record(true)));
        QCOMPARE(applied.size(), 1);
        QCOMPARE(applied[0].first, static_cast<qintptr>(42));
        QCOMPARE(applied[0].second, (Opt {Opt::Type::BoundIf4, 10, {}}));
        applied.clear();
        QVERIFY(!WakePlan::bindToPlannedInterface(42, v4target, Os::MacOS, record(false)));   // OS refused
        QCOMPARE(applied.size(), 1);
        applied.clear();
        QVERIFY(!WakePlan::bindToPlannedInterface(42, v4target, Os::Other, record(true)));    // no way to bind
        QVERIFY(!WakePlan::bindToPlannedInterface(-1, v4target, Os::MacOS, record(true)));    // no socket
        QVERIFY(!WakePlan::bindToPlannedInterface(42, noIndex, Os::MacOS, record(true)));     // unknown interface
        QVERIFY(applied.isEmpty());

        // Linux before 5.7: SO_BINDTODEVICE fails with EPERM, IP_UNICAST_IF is used instead;
        // the first accepted option wins, and if both fail nothing is sent
        auto failFirst = [&applied](qintptr fd, const Opt& o) {
            applied.append({fd, o});
            return o.type != Opt::Type::BindToDevice;
        };
        QVERIFY(WakePlan::bindToPlannedInterface(7, v4target, Os::Linux, failFirst));
        QCOMPARE(applied.size(), 2);
        QCOMPARE(applied[0].second.type, Opt::Type::BindToDevice);
        QCOMPARE(applied[1].second, (Opt {Opt::Type::UnicastIf4, 10, {}}));
        applied.clear();
        QVERIFY(WakePlan::bindToPlannedInterface(7, v6target, Os::Linux, record(true)));
        QCOMPARE(applied.size(), 1); // SO_BINDTODEVICE accepted: no fallback
        QCOMPARE(applied[0].second.type, Opt::Type::BindToDevice);
        applied.clear();
        QVERIFY(!WakePlan::bindToPlannedInterface(7, v6target, Os::Linux, record(false)));
        QCOMPARE(applied.size(), 2);
        QCOMPARE(applied[1].second, (Opt {Opt::Type::UnicastIf6, 10, {}}));
        applied.clear();

#ifdef Q_OS_DARWIN
        // The real option on this OS: IP_BOUND_IF / IPV6_BOUND_IF accept lo0 and refuse a
        // nonexistent interface index
        const int lo0 = QNetworkInterface::interfaceIndexFromName(QStringLiteral("lo0"));
        QVERIFY(lo0 > 0);
        QUdpSocket s4;
        QVERIFY(s4.bind(QHostAddress::LocalHost, 0));
        QVERIFY(WakePlan::applyBindOption(s4.socketDescriptor(), Opt {Opt::Type::BoundIf4, static_cast<quint32>(lo0), {}}));
        QVERIFY(!WakePlan::applyBindOption(s4.socketDescriptor(), Opt {Opt::Type::BoundIf4, 0x7ffffff0u, {}}));
        QVERIFY(!WakePlan::applyBindOption(s4.socketDescriptor(), Opt {Opt::Type::BindToDevice, 0, QByteArray("lo0")}));
        QVERIFY(!WakePlan::applyBindOption(s4.socketDescriptor(), Opt {Opt::Type::UnicastIf4, static_cast<quint32>(lo0), {}}));
        QUdpSocket s6;
        if (s6.bind(QHostAddress::LocalHostIPv6, 0)) {
            QVERIFY(WakePlan::applyBindOption(s6.socketDescriptor(), Opt {Opt::Type::BoundIf6, static_cast<quint32>(lo0), {}}));
        }
        QVERIFY(!WakePlan::applyBindOption(-1, Opt {Opt::Type::BoundIf4, static_cast<quint32>(lo0), {}}));
#endif
#ifdef Q_OS_LINUX
        // The real options on Linux: SO_BINDTODEVICE (may need privilege before 5.7) and the
        // IP(V6)_UNICAST_IF fallback accept lo and refuse a nonexistent index
        const int lo = QNetworkInterface::interfaceIndexFromName(QStringLiteral("lo"));
        QVERIFY(lo > 0);
        QUdpSocket l4;
        QVERIFY(l4.bind(QHostAddress::LocalHost, 0));
        QVERIFY(WakePlan::applyBindOption(l4.socketDescriptor(), Opt {Opt::Type::UnicastIf4, static_cast<quint32>(lo), {}}));
        QVERIFY(!WakePlan::applyBindOption(l4.socketDescriptor(), Opt {Opt::Type::UnicastIf4, 0x7ffffff0u, {}}));
        QVERIFY(!WakePlan::applyBindOption(l4.socketDescriptor(), Opt {Opt::Type::BoundIf4, static_cast<quint32>(lo), {}}));
        qInfo("SO_BINDTODEVICE(lo) as this user: %s",
              WakePlan::applyBindOption(l4.socketDescriptor(), Opt {Opt::Type::BindToDevice, 0, QByteArray("lo")}) ? "accepted" : "refused");
        QVERIFY(!WakePlan::applyBindOption(l4.socketDescriptor(), Opt {Opt::Type::BindToDevice, 0, QByteArray("nosuchif0")}));
        WakePlan::Target loTarget {QHostAddress(QStringLiteral("127.0.0.1")), 0, QStringLiteral("lo"), lo, QHostAddress::LocalHost};
        QUdpSocket l4b;
        QVERIFY(l4b.bind(QHostAddress::LocalHost, 0));
        QVERIFY(WakePlan::bindToPlannedInterface(l4b.socketDescriptor(), loTarget));
        QUdpSocket l6;
        if (l6.bind(QHostAddress::LocalHostIPv6, 0)) {
            QVERIFY(WakePlan::applyBindOption(l6.socketDescriptor(), Opt {Opt::Type::UnicastIf6, static_cast<quint32>(lo), {}}));
        }
#endif
    }
};

int runLanPolicyTests(int argc, char** argv)
{
    TestLanPolicy tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_lanpolicy.moc"
