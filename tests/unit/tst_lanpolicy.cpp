#include <QtTest>

#include "backend/lanpolicy.h"
#include "backend/wakeplan.h"
#include "tests.h"

namespace {

QHostAddress scoped(const char* address, const char* scope)
{
    QHostAddress a(QString::fromLatin1(address));
    a.setScopeId(QString::fromLatin1(scope));
    return a;
}

WakePlan::Nic nic(const char* name, bool up, bool p2p, bool broadcast, QList<WakePlan::NicAddress> addresses)
{
    WakePlan::Nic n;
    n.name = QString::fromLatin1(name);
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
// broadcast), a Linux-style wg0, a bridge, a second physical LAN without the host (en5), a
// down interface and loopback.
QList<WakePlan::Nic> fakeInterfaces()
{
    return {
        nic("lo0", true, false, false, {v4("127.0.0.1", 8), v6(QHostAddress(QStringLiteral("::1")), 128)}),
        nic("en0", true, false, true, {v4("192.168.20.10", 24, "192.168.20.255"),
                                       v6(scoped("fe80::10", "en0"), 64),
                                       v6(QHostAddress(QStringLiteral("fd00:8::10")), 64)}),
        nic("en5", true, false, true, {v4("192.168.50.2", 24, "192.168.50.255"), v6(scoped("fe80::5", "en5"), 64)}),
        nic("awdl0", true, false, true, {v6(scoped("fe80::a", "awdl0"), 64)}),
        nic("llw0", true, false, true, {v6(scoped("fe80::b", "llw0"), 64)}),
        nic("utun0", true, true, false, {v6(scoped("fe80::c0", "utun0"), 64)}),
        nic("utun2", true, true, false, {v6(scoped("fe80::c2", "utun2"), 64)}),
        nic("utun3", true, false, true, {v4("10.99.0.2", 24, "10.99.0.255"), v6(scoped("fe80::c3", "utun3"), 64)}),
        nic("utun4", true, true, false, {v4("10.8.0.6", 32), v6(scoped("fe80::c4", "utun4"), 64)}),
        nic("wg0", true, false, true, {v4("10.66.0.2", 24, "10.66.0.255")}),
        nic("bridge0", true, false, true, {v4("192.168.2.1", 24, "192.168.2.255")}),
        nic("en7", false, false, true, {v4("192.168.9.5", 24, "192.168.9.255")}),
        nic("en9", true, true, true, {v4("192.168.70.2", 24, "192.168.70.255")}),
        nic("en10", true, false, false, {v4("192.168.71.2", 24, "192.168.71.255")}),
    };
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
            if (WakePlan::isPhysicalLanInterface(n)) {
                physical.append(n.name);
            }
        }
        // utun3 and wg0 claim broadcast and are not point-to-point: their names exclude them
        QCOMPARE(physical, (QStringList{QStringLiteral("en0"), QStringLiteral("en5")}));
        for (const char* name : {"tun0", "tap1", "ipsec0", "ppp0", "wg1", "gif0", "stf0", "awdl1", "llw1",
                                 "bridge100", "utun9", "UTUN1", "zt0", "tailscale0", "vmnet8", "docker0", "ap1"}) {
            QVERIFY2(!WakePlan::isPhysicalLanInterface(nic(name, true, false, true, {v4("192.168.1.2", 24)})), name);
        }
        QVERIFY(WakePlan::isPhysicalLanInterface(nic("en1", true, false, true, {})));
        QVERIFY(WakePlan::isPhysicalLanInterface(nic("eth0", true, false, true, {})));
    }

    void wakeTargetsStayOnTheHostsLan()
    {
        // The live failure: the host was last seen at 192.168.20.64 (en0); it also has a public
        // address and an address in the WireGuard subnet. Only en0 gets packets: the host, the
        // 192.168.20.0/24 directed broadcast and ff02::1 on en0. No 255.255.255.255, no
        // 10.99.0.255, no ff02::1 on utun*/llw0/awdl0/en5, no 192.168.50.255.
        const QList<WakePlan::HostAddress> host {
            {QHostAddress(QStringLiteral("192.168.20.64")), 47989},
            {QHostAddress(QStringLiteral("203.0.113.5")), 47989},
            {QHostAddress(QStringLiteral("10.99.0.9")), 47989},
        };
        QCOMPARE(describe(WakePlan::planTargets(fakeInterfaces(), host)),
                 (QStringList{QStringLiteral("192.168.20.255/0/en0"),
                              QStringLiteral("192.168.20.64/47989/en0"),
                              QStringLiteral("ff02::1%en0/0/en0")}));

        // Only reachable through the VPN, or only publicly: nothing at all
        QVERIFY(WakePlan::planTargets(fakeInterfaces(), {{QHostAddress(QStringLiteral("10.99.0.9")), 47989}}).isEmpty());
        QVERIFY(WakePlan::planTargets(fakeInterfaces(), {{QHostAddress(QStringLiteral("10.66.0.9")), 47989}}).isEmpty());
        QVERIFY(WakePlan::planTargets(fakeInterfaces(), {{QHostAddress(QStringLiteral("203.0.113.5")), 47989}}).isEmpty());
        QVERIFY(WakePlan::planTargets(fakeInterfaces(), {}).isEmpty());
        // A private address on no local subnet (another LAN, or behind a bridge/down/p2p NIC)
        for (const char* a : {"192.168.99.4", "192.168.2.20", "192.168.9.7", "192.168.70.9", "192.168.71.9"}) {
            QVERIFY2(WakePlan::planTargets(fakeInterfaces(), {{QHostAddress(QString::fromLatin1(a)), 47989}}).isEmpty(), a);
        }
        // Stored broadcast or limited broadcast addresses are never "the host"
        QVERIFY(WakePlan::planTargets(fakeInterfaces(), {{QHostAddress(QStringLiteral("192.168.20.255")), 47989},
                                                         {QHostAddress(QStringLiteral("255.255.255.255")), 47989}}).isEmpty());
        // IPv4-mapped IPv6 is the IPv4 address
        QCOMPARE(describe(WakePlan::planTargets(fakeInterfaces(), {{QHostAddress(QStringLiteral("::ffff:192.168.20.64")), 48989}})),
                 (QStringList{QStringLiteral("192.168.20.255/0/en0"),
                              QStringLiteral("192.168.20.64/48989/en0"),
                              QStringLiteral("ff02::1%en0/0/en0")}));
    }

    void wakeIpv6StaysOnTheInterfaceWhereTheHostWasSeen()
    {
        // A scoped link-local host address selects its interface; ff02::1 goes only there
        QCOMPARE(describe(WakePlan::planTargets(fakeInterfaces(), {{scoped("fe80::64", "en5"), 47989}})),
                 (QStringList{QStringLiteral("fe80::64%en5/47989/en5"), QStringLiteral("ff02::1%en5/0/en5")}));
        // On a tunnel or AWDL scope, or without a scope: nothing
        for (const char* scope : {"utun3", "awdl0", "llw0", ""}) {
            QVERIFY2(WakePlan::planTargets(fakeInterfaces(), {{scoped("fe80::64", scope), 47989}}).isEmpty(), scope);
        }
        // A unique-local address inside en0's prefix
        QCOMPARE(describe(WakePlan::planTargets(fakeInterfaces(), {{QHostAddress(QStringLiteral("fd00:8::64")), 47989}})),
                 (QStringList{QStringLiteral("fd00:8::64/47989/en0"), QStringLiteral("ff02::1%en0/0/en0")}));
        QVERIFY(WakePlan::planTargets(fakeInterfaces(), {{QHostAddress(QStringLiteral("fd00:9::64")), 47989}}).isEmpty());
    }

    void wakeTargetsUseTheSubnetBroadcast()
    {
        // No broadcast reported by the OS: computed from the prefix; /31 and /32 have none
        QList<WakePlan::Nic> nics {nic("en0", true, false, true, {v4("10.1.2.3", 20)})};
        QCOMPARE(describe(WakePlan::planTargets(nics, {{QHostAddress(QStringLiteral("10.1.9.9")), 47989}})),
                 (QStringList{QStringLiteral("10.1.15.255/0/en0"), QStringLiteral("10.1.9.9/47989/en0")}));
        nics = {nic("en0", true, false, true, {v4("192.168.1.2", 31)})};
        QCOMPARE(describe(WakePlan::planTargets(nics, {{QHostAddress(QStringLiteral("192.168.1.3")), 47989}})),
                 (QStringList{QStringLiteral("192.168.1.3/47989/en0")}));
        // A public subnet on the LAN interface: refused by the LAN policy
        nics = {nic("en0", true, false, true, {v4("198.51.100.2", 24, "198.51.100.255")})};
        QVERIFY(WakePlan::planTargets(nics, {{QHostAddress(QStringLiteral("198.51.100.7")), 47989}}).isEmpty());
        // Two known addresses on the same subnet share one broadcast target
        nics = {nic("en0", true, false, true, {v4("192.168.20.10", 24, "192.168.20.255")})};
        QCOMPARE(describe(WakePlan::planTargets(nics, {{QHostAddress(QStringLiteral("192.168.20.64")), 47989},
                                                        {QHostAddress(QStringLiteral("192.168.20.65")), 47989}})),
                 (QStringList{QStringLiteral("192.168.20.255/0/en0"),
                              QStringLiteral("192.168.20.64/47989/en0"),
                              QStringLiteral("192.168.20.65/47989/en0")}));
    }
};

int runLanPolicyTests(int argc, char** argv)
{
    TestLanPolicy tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_lanpolicy.moc"
