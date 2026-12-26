#include "nvcomputer.h"
#include "nvapp.h"
#include "lanpolicy.h"
#include "wakeplan.h"

#include <QUdpSocket>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QXmlStreamReader>

#include <algorithm>
#include <atomic>

#define SER_NAME "hostname"
#define SER_UUID "uuid"
#define SER_MAC "mac"
#define SER_LOCALADDR "localaddress"
#define SER_LOCALPORT "localport"
#define SER_REMOTEADDR "remoteaddress"
#define SER_REMOTEPORT "remoteport"
#define SER_MANUALADDR "manualaddress"
#define SER_MANUALPORT "manualport"
#define SER_IPV6ADDR "ipv6address"
#define SER_IPV6PORT "ipv6port"
#define SER_APPLIST "apps"
#define SER_SRVCERT "srvcert"
#define SER_CUSTOMNAME "customname"
#define SER_NVIDIASOFTWARE "nvidiasw"

QString NvComputer::sanitizeHostName(const QString& name)
{
    return sanitizeHostString(name, kMaxHostNameLength);
}

bool NvComputer::isSafeHostToken(const QString& token)
{
    if (token.isEmpty() || token.size() > 32) {
        return false;
    }
    for (const QChar c : token) {
        const ushort u = c.unicode();
        if (!((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '_' || u == '.' || u == '-')) {
            return false;
        }
    }
    return true;
}

QString NvComputer::sanitizeHostString(const QString& name, int maxLength)
{
    QString out;
    out.reserve(std::min<qsizetype>(name.size(), maxLength));
    bool pendingSpace = false;
    for (qsizetype i = 0; i < name.size(); ++i) {
        const QChar c = name.at(i);
        if (c == QLatin1Char('<') || c == QLatin1Char('>') || c == QLatin1Char('&')) {
            continue;
        }
        if (c.isSpace()) {
            pendingSpace = !out.isEmpty();
            continue;
        }
        char32_t cp = c.unicode();
        qsizetype units = 1;
        if (c.isHighSurrogate() && i + 1 < name.size() && name.at(i + 1).isLowSurrogate()) {
            cp = QChar::surrogateToUcs4(c, name.at(i + 1));
            units = 2;
        }
        else if (c.isSurrogate()) {
            continue; // unpaired surrogate
        }
        const QChar::Category cat = QChar::category(cp);
        if (cat == QChar::Other_Control || cat == QChar::Other_Format ||
                cat == QChar::Separator_Line || cat == QChar::Separator_Paragraph ||
                cat == QChar::Other_NotAssigned || cat == QChar::Other_PrivateUse) {
            i += units - 1;
            continue;
        }
        const qsizetype needed = (pendingSpace ? 1 : 0) + units;
        if (out.size() + needed > maxLength) {
            break;
        }
        if (pendingSpace) {
            out.append(QLatin1Char(' '));
            pendingSpace = false;
        }
        out.append(name.mid(i, units));
        i += units - 1;
    }
    return out;
}

bool NvComputer::isValidUuid(const QString& uuid)
{
    // Sunshine reports a canonical 8-4-4-4-12 hex UUID, GameStream 16 hex digits: hex digits
    // and dashes only, starting with a hex digit, so a UUID can never look like an option
    // ("-platformpluginpath") or a path component.
    if (uuid.isEmpty() || uuid.size() > 64) {
        return false;
    }
    for (int i = 0; i < uuid.size(); ++i) {
        const ushort u = uuid.at(i).unicode();
        const bool hex = (u >= '0' && u <= '9') || (u >= 'A' && u <= 'F') || (u >= 'a' && u <= 'f');
        if (!hex && (i == 0 || u != '-')) {
            return false;
        }
    }
    return true;
}

NvComputer::NvComputer(QSettings& settings)
{
    this->name = settings.value(SER_NAME).toString();
    const QString rawUuid = settings.value(SER_UUID).toString();
    this->uuid = isValidUuid(rawUuid) ? rawUuid : QString();
    this->hasCustomName = settings.value(SER_CUSTOMNAME).toBool();
    if (!this->hasCustomName) {
        // A host-provided name persisted by an older version may still contain markup
        this->name = sanitizeHostName(this->name);
        if (this->name.isEmpty()) {
            this->name = "UNKNOWN";
        }
    }
    this->macAddress = settings.value(SER_MAC).toByteArray();
    this->localAddress = NvAddress(settings.value(SER_LOCALADDR).toString(),
                                   settings.value(SER_LOCALPORT, QVariant(DEFAULT_HTTP_PORT)).toUInt());
    if (!this->localAddress.isNull() &&
            !LanPolicy::isPermittedConnectionTarget(QHostAddress(this->localAddress.address()))) {
        this->localAddress = NvAddress();
    }
    // A WAN address persisted by older versions is dropped (and purged from settings on the
    // next save): this client is LAN-only and never contacts it.
    this->remoteAddress = NvAddress();
    this->ipv6Address = NvAddress(settings.value(SER_IPV6ADDR).toString(),
                                  settings.value(SER_IPV6PORT, QVariant(DEFAULT_HTTP_PORT)).toUInt());
    if (!this->ipv6Address.isNull() &&
            !LanPolicy::isPermittedConnectionTarget(QHostAddress(this->ipv6Address.address()))) {
        this->ipv6Address = NvAddress();
    }
    this->manualAddress = NvAddress(settings.value(SER_MANUALADDR).toString(),
                                    settings.value(SER_MANUALPORT, QVariant(DEFAULT_HTTP_PORT)).toUInt());
    if (!this->manualAddress.isNull() &&
            !LanPolicy::isPermittedConnectionTarget(QHostAddress(this->manualAddress.address()))) {
        this->manualAddress = NvAddress();
    }
    this->serverCert = QSslCertificate(settings.value(SER_SRVCERT).toByteArray());
    this->isNvidiaServerSoftware = settings.value(SER_NVIDIASOFTWARE).toBool();

    int appCount = settings.beginReadArray(SER_APPLIST);
    this->appList.reserve(appCount);
    for (int i = 0; i < appCount; i++) {
        settings.setArrayIndex(i);

        NvApp app(settings);
        this->appList.append(app);
    }
    settings.endArray();
    sortAppList();

    this->currentGameId = 0;
    this->pairState = PS_UNKNOWN;
    this->state = CS_UNKNOWN;
    this->gfeVersion = nullptr;
    this->appVersion = nullptr;
    this->maxLumaPixelsHEVC = 0;
    this->serverCodecModeSupport = 0;
    this->pendingQuit = false;
    this->gpuModel = nullptr;
    this->isSupportedServerVersion = true;
    this->externalPort = this->remoteAddress.port();
    this->activeHttpsPort = 0;
}

void NvComputer::setRemoteAddress(QHostAddress address)
{
    QWriteLocker lock(&this->lock);

    Q_ASSERT(this->externalPort != 0);

    this->remoteAddress = NvAddress(address, this->externalPort);
}

void NvComputer::serialize(QSettings& settings, bool serializeApps) const
{
    QReadLocker lock(&this->lock);

    settings.setValue(SER_NAME, name);
    settings.setValue(SER_CUSTOMNAME, hasCustomName);
    settings.setValue(SER_UUID, uuid);
    settings.setValue(SER_MAC, macAddress);
    settings.setValue(SER_LOCALADDR, localAddress.address());
    settings.setValue(SER_LOCALPORT, localAddress.port());
    settings.setValue(SER_REMOTEADDR, remoteAddress.address());
    settings.setValue(SER_REMOTEPORT, remoteAddress.port());
    settings.setValue(SER_IPV6ADDR, ipv6Address.address());
    settings.setValue(SER_IPV6PORT, ipv6Address.port());
    settings.setValue(SER_MANUALADDR, manualAddress.address());
    settings.setValue(SER_MANUALPORT, manualAddress.port());
    settings.setValue(SER_SRVCERT, serverCert.toPem());
    settings.setValue(SER_NVIDIASOFTWARE, isNvidiaServerSoftware);

    // Avoid deleting an existing applist if we couldn't get one
    if (!appList.isEmpty() && serializeApps) {
        settings.remove(SER_APPLIST);
        settings.beginWriteArray(SER_APPLIST);
        for (int i = 0; i < appList.count(); i++) {
            settings.setArrayIndex(i);
            appList.at(i).serialize(settings);
        }
        settings.endArray();
    }
}

bool NvComputer::isEqualSerialized(const NvComputer &that) const
{
    return this->name == that.name &&
           this->hasCustomName == that.hasCustomName &&
           this->uuid == that.uuid &&
           this->macAddress == that.macAddress &&
           this->localAddress == that.localAddress &&
           this->remoteAddress == that.remoteAddress &&
           this->ipv6Address == that.ipv6Address &&
           this->manualAddress == that.manualAddress &&
           this->serverCert == that.serverCert &&
           this->isNvidiaServerSoftware == that.isNvidiaServerSoftware &&
           this->appList == that.appList;
}

void NvComputer::sortAppList()
{
    std::stable_sort(appList.begin(), appList.end(), [](const NvApp& app1, const NvApp& app2) {
       return app1.name.toLower() < app2.name.toLower();
    });
}

NvComputer::NvComputer(NvHTTP& http, QString serverInfo)
{
    this->serverCert = http.serverCert();

    this->hasCustomName = false;
    this->name = sanitizeHostName(NvHTTP::getXmlString(serverInfo, "hostname"));
    if (this->name.isEmpty()) {
        this->name = "UNKNOWN";
    }

    const QString rawUuid = NvHTTP::getXmlString(serverInfo, "uniqueid");
    this->uuid = isValidUuid(rawUuid) ? rawUuid : QString();
    QString newMacString = NvHTTP::getXmlString(serverInfo, "mac");
    if (newMacString != "00:00:00:00:00:00") {
        QStringList macOctets = newMacString.split(':');
        for (const QString& macOctet : std::as_const(macOctets)) {
            this->macAddress.append((char) macOctet.toInt(nullptr, 16));
        }
    }

    QString codecSupport = NvHTTP::getXmlString(serverInfo, "ServerCodecModeSupport");
    if (!codecSupport.isEmpty()) {
        this->serverCodecModeSupport = codecSupport.toInt();
    }
    else {
        // Assume H.264 is always supported
        this->serverCodecModeSupport = SCM_H264;
    }

    QString maxLumaPixelsHEVC = NvHTTP::getXmlString(serverInfo, "MaxLumaPixelsHEVC");
    if (!maxLumaPixelsHEVC.isEmpty()) {
        this->maxLumaPixelsHEVC = maxLumaPixelsHEVC.toInt();
    }
    else {
        this->maxLumaPixelsHEVC = 0;
    }

    this->displayModes = NvHTTP::getDisplayModeList(serverInfo);
    std::stable_sort(this->displayModes.begin(), this->displayModes.end(),
                     [](const NvDisplayMode& mode1, const NvDisplayMode& mode2) {
        return (uint64_t)mode1.width * mode1.height * mode1.refreshRate <
                (uint64_t)mode2.width * mode2.height * mode2.refreshRate;
    });

    // We can get an IPv4 loopback address if we're using the GS IPv6 Forwarder
    this->localAddress = NvAddress(NvHTTP::getXmlString(serverInfo, "LocalIP"), http.httpPort());
    if (this->localAddress.address().startsWith("127.") ||
            !LanPolicy::isPermittedConnectionTarget(QHostAddress(this->localAddress.address()))) {
        this->localAddress = NvAddress();
    }

    QString httpsPort = NvHTTP::getXmlString(serverInfo, "HttpsPort");
    if (httpsPort.isEmpty() || (this->activeHttpsPort = httpsPort.toUShort()) == 0) {
        this->activeHttpsPort = DEFAULT_HTTPS_PORT;
    }

    // This is an extension which is not present in GFE. It is present for Sunshine to be able
    // to support dynamic HTTP WAN ports without requiring the user to manually enter the port.
    QString remotePortStr = NvHTTP::getXmlString(serverInfo, "ExternalPort");
    if (remotePortStr.isEmpty() || (this->externalPort = remotePortStr.toUShort()) == 0) {
        this->externalPort = http.httpPort();
    }

    // The host-reported WAN address (ExternalIP) is deliberately ignored: this client is
    // LAN-only and must never poll, stream to or send Wake-on-LAN packets to it.
    this->remoteAddress = NvAddress();

    // Real Nvidia host software (GeForce Experience and RTX Experience) both use the 'Mjolnir'
    // codename in the state field and no version of Sunshine does. We can use this to bypass
    // some assumptions about Nvidia hardware that don't apply to Sunshine hosts.
    this->isNvidiaServerSoftware = NvHTTP::getXmlString(serverInfo, "state").contains("MJOLNIR");

    this->pairState = NvHTTP::getXmlString(serverInfo, "PairStatus") == "1" ?
                PS_PAIRED : PS_NOT_PAIRED;
    this->currentGameId = NvHTTP::getCurrentGame(serverInfo);
    this->appVersion = NvHTTP::getXmlString(serverInfo, "appversion");
    this->gfeVersion = NvHTTP::getXmlString(serverInfo, "GfeVersion");
    this->gpuModel = NvHTTP::getXmlString(serverInfo, "gputype");
    this->activeAddress = http.address();
    this->state = NvComputer::CS_ONLINE;
    this->pendingQuit = false;
    // The online GFE compatibility list is not fetched (LAN-only client); without that
    // list every server version was already treated as supported.
    this->isSupportedServerVersion = true;


    // secure-desktop-stream feature discovery (DESIGN 3.1). The authoritative per-client
    // answer comes from /sds/v1/capabilities once a stream is up.
    this->sdsVersion = qMax(0, NvHTTP::getXmlString(serverInfo, "sdsVersion").toInt());
    this->sdsPairingVersion = qMax(
        qMax(0, NvHTTP::getXmlString(serverInfo, "sdsPairingVersion").toInt()),
        qMax(0, NvHTTP::getXmlString(serverInfo, "PairingVersion").toInt()));
    this->sdsChannelKdf = (NvHTTP::getXmlString(serverInfo, "sdsChannelKdf") == QLatin1String("1"));
    this->sdsCnsa2Required = (NvHTTP::getXmlString(serverInfo, "sdsCnsa2Required") == QLatin1String("1"));
    this->sdsHostOs.clear();
    this->sdsFeatures.clear();
    this->sdsEncoders.clear();
    this->sdsLosslessBackends.clear();
    this->sdsDisplayBackends.clear();
    this->sdsDefaultDisplayBackend.clear();
    this->sdsSoftwareCodecModeSupport = 0;
    this->sdsAdapters.clear();
    this->sdsBuildCommit.clear();
    this->sdsBuildVersion.clear();
    if (this->sdsVersion > 0) {
        const QString rawHostOs = NvHTTP::getXmlString(serverInfo, "sdsHostOs").trimmed().toLower();
        if (rawHostOs == QLatin1String("linux") ||
            rawHostOs == QLatin1String("windows") ||
            rawHostOs == QLatin1String("macos")) {
            this->sdsHostOs = rawHostOs;
        }
        const QStringList features = NvHTTP::getXmlString(serverInfo, "sdsFeatures").split(',', Qt::SkipEmptyParts);
        for (const QString& feature : features) {
            QString f = feature.trimmed().toLower();
            if ((f == "clipboard" || f == "files" || f == "mic" || f == "file_clipboard" ||
                 f == "focus_context" || f == "input_locks" ||
                 f == "host_encoder" || f == "host_capture_adapter" || f == "host_resolution" ||
                 f == "host_display_backend" ||
                 f == "lazy_clipboard" || f == "xdnd_drop" || f == "hw_ycocgr_444" ||
                 f == "adaptive_tile_refinement" || f == "lossless_video") &&
                !this->sdsFeatures.contains(f)) {
                this->sdsFeatures.append(f);
            }
        }

        const QStringList encoders = NvHTTP::getXmlString(serverInfo, "sdsEncoders").split(',', Qt::SkipEmptyParts);
        for (const QString& enc : encoders) {
            QString e = enc.trimmed().toLower();
            if (isSafeHostToken(e) && !this->sdsEncoders.contains(e)) {
                this->sdsEncoders.append(e);
            }
        }

        const QStringList backends = NvHTTP::getXmlString(serverInfo, "sdsLosslessBackends").split(',', Qt::SkipEmptyParts);
        for (const QString& b : backends) {
            QString bn = b.trimmed().toLower();
            if (isSafeHostToken(bn) && !this->sdsLosslessBackends.contains(bn)) {
                this->sdsLosslessBackends.append(bn);
            }
        }

        const QStringList displayBackends = NvHTTP::getXmlString(serverInfo, "sdsDisplayBackends").split(',', Qt::SkipEmptyParts);
        for (const QString& db : displayBackends) {
            QString d = db.trimmed().toLower();
            if ((d == "wayland" || d == "x11") && !this->sdsDisplayBackends.contains(d)) {
                this->sdsDisplayBackends.append(d);
            }
        }
        const QString defaultDb = NvHTTP::getXmlString(serverInfo, "sdsDefaultDisplayBackend").trimmed().toLower();
        if ((defaultDb == "wayland" || defaultDb == "x11") && this->sdsDisplayBackends.contains(defaultDb)) {
            this->sdsDefaultDisplayBackend = defaultDb;
        }

        this->sdsSoftwareCodecModeSupport = NvHTTP::getXmlString(serverInfo, "sdsSoftwareCodecModeSupport").toInt();

        const QString rawBuildCommit = NvHTTP::getXmlString(serverInfo, "sdsBuildCommit").trimmed().toLower();
        auto isValidHexCommit = [](const QString& c) -> bool {
            if (c.size() < 7 || c.size() > 64) {
                return false;
            }
            for (const QChar ch : c) {
                const ushort u = ch.unicode();
                if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f'))) {
                    return false;
                }
            }
            return true;
        };
        if (isValidHexCommit(rawBuildCommit)) {
            this->sdsBuildCommit = rawBuildCommit;
        }

        const QString rawBuildVersion = NvHTTP::getXmlString(serverInfo, "sdsBuildVersion").trimmed();
        auto isValidVersionToken = [](const QString& v) -> bool {
            if (v.isEmpty() || v.size() > 64 || v.startsWith(QLatin1Char('-'))) {
                return false;
            }
            for (const QChar ch : v) {
                const ushort u = ch.unicode();
                if (!((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
                      (u >= '0' && u <= '9') || u == '.' || u == '_' || u == '+' || u == '-')) {
                    return false;
                }
            }
            return true;
        };
        if (isValidVersionToken(rawBuildVersion)) {
            this->sdsBuildVersion = rawBuildVersion;
        }

        QXmlStreamReader xmlReader(serverInfo);
        bool inAdapters = false;
        while (!xmlReader.atEnd()) {
            QXmlStreamReader::TokenType token = xmlReader.readNext();
            if (token == QXmlStreamReader::StartElement) {
                if (xmlReader.name() == QStringLiteral("sdsAdapters")) {
                    inAdapters = true;
                }
                else if (inAdapters && xmlReader.name() == QStringLiteral("Adapter")) {
                    this->sdsAdapters.append(NvHostAdapter());
                }
                else if (inAdapters && !this->sdsAdapters.isEmpty()) {
                    if (xmlReader.name() == QStringLiteral("ID")) {
                        this->sdsAdapters.last().id = xmlReader.readElementText().trimmed();
                    }
                    else if (xmlReader.name() == QStringLiteral("Name")) {
                        // Shown in the GPU selection combo boxes
                        this->sdsAdapters.last().name = sanitizeHostString(xmlReader.readElementText(), kMaxHostLabelLength);
                    }
                    else if (xmlReader.name() == QStringLiteral("PciSlot")) {
                        this->sdsAdapters.last().pciSlot = sanitizeHostString(xmlReader.readElementText(), kMaxHostNameLength);
                    }
                    else if (xmlReader.name() == QStringLiteral("Default")) {
                        this->sdsAdapters.last().isDefault = (xmlReader.readElementText().trimmed().toInt() != 0);
                    }
                    else if (xmlReader.name() == QStringLiteral("CaptureDefault")) {
                        this->sdsAdapters.last().isCaptureDefault = (xmlReader.readElementText().trimmed().toInt() != 0);
                    }
                }
            }
            else if (token == QXmlStreamReader::EndElement) {
                if (xmlReader.name() == QStringLiteral("sdsAdapters")) {
                    inAdapters = false;
                }
            }
        }
        // The id is sent back to the host unchanged, so an adapter whose id would need
        // sanitizing (markup, controls, overlong) is dropped instead.
        this->sdsAdapters.erase(std::remove_if(this->sdsAdapters.begin(), this->sdsAdapters.end(),
                                               [](const NvHostAdapter& adapter) {
                                                   return adapter.id.isEmpty() ||
                                                          sanitizeHostString(adapter.id, 256) != adapter.id;
                                               }),
                                this->sdsAdapters.end());
    }

    this->maxPackedWidth = 0;
    this->maxPackedHeight = 0;
    const QString maxPackedStr = NvHTTP::getXmlString(serverInfo, "sdsPacked444MaxSize").trimmed();
    if (!maxPackedStr.isEmpty()) {
        const int sep = maxPackedStr.indexOf('x', 0, Qt::CaseInsensitive);
        if (sep > 0) {
            bool okW = false;
            bool okH = false;
            const int w = maxPackedStr.left(sep).trimmed().toInt(&okW);
            const int h = maxPackedStr.mid(sep + 1).trimmed().toInt(&okH);
            if (okW && okH && w > 0 && h > 0) {
                this->maxPackedWidth = w;
                this->maxPackedHeight = h;
            }
        }
    }
}

bool NvComputer::wake() const
{
    QByteArray wolPayload;

    {
        QReadLocker readLocker(&lock);

        if (state == NvComputer::CS_ONLINE) {
            qWarning() << name << "is already online";
            return true;
        }

        if (macAddress.isEmpty()) {
            qWarning() << name << "has no MAC address stored";
            return false;
        }

        // Create the WoL payload
        wolPayload.append(QByteArray::fromHex("FFFFFFFFFFFF"));
        for (int i = 0; i < 16; i++) {
            wolPayload.append(macAddress);
        }
        Q_ASSERT(wolPayload.size() == 102);
    }

    // Ports used as-is
    const quint16 STATIC_WOL_PORTS[] = {
        9, // Standard WOL port (privileged port)
        47009, // Port opened by Moonlight Internet Hosting Tool for WoL (non-privileged port)
    };

    // Ports offset by the HTTP base port for hosts using alternate ports
    const quint16 DYNAMIC_WOL_PORTS[] = {
        47998, 47999, 48000, 48002, 48010, // Ports opened by GFE
    };

    // LAN only (WakePlan): the host's known private/link-local addresses that lie on a
    // physical LAN interface, the directed broadcast of that subnet (in case the host timed out
    // of ARP caches) and, for IPv6, ff02::1 on the interface where the host was seen. Never
    // 255.255.255.255, VPN/tunnel/AWDL interfaces or other subnets the client is on.
    QList<WakePlan::HostAddress> hostAddresses;
    QSet<quint16> basePortSet;
    const auto uniqueHostAddresses = uniqueAddresses();
    for (const NvAddress& addr : uniqueHostAddresses) {
        QHostAddress literal;
        // Literals only: QHostInfo::fromName() could do a slow (and non-LAN) DNS lookup
        if (literal.setAddress(addr.address())) {
            hostAddresses.append({literal, addr.port()});
            basePortSet.insert(addr.port());
        }
    }

    const QList<WakePlan::Nic> nics = WakePlan::systemInterfaces();
    const QList<WakePlan::Target> targets = WakePlan::planTargets(nics, hostAddresses);
    if (targets.isEmpty()) {
        qInfo().noquote() << "Not sending WoL packets to" << name << "- no known address on a local physical LAN";
        // Explain why once per run (e.g. a Linux bridge/bond LAN, which is not used, or an
        // unsupported platform, where Wake-on-LAN fails closed)
        static std::atomic_bool explained {false};
        if (!explained.exchange(true)) {
            const QStringList lines = WakePlan::explainInterfaces(nics);
            for (const QString& line : lines) {
                qInfo().noquote() << "WoL interface" << line;
            }
        }
    }

    bool success = false;
    for (const WakePlan::Target& target : targets) {
        const QHostAddress& address = target.address;
        // WakePlan only yields LAN targets; check again before sending
        if (!LanPolicy::isPermittedWakeTarget(address) || address == QHostAddress(QHostAddress::Broadcast)) {
            qInfo().noquote() << "Not sending WoL packet to non-LAN address" << address.toString();
            continue;
        }

        // Tie the socket to the planned interface: bound to that interface's own address and
        // pinned with the OS option (IP_BOUND_IF / SO_BINDTODEVICE / IP_UNICAST_IF), so routing
        // (e.g. a more specific VPN route) can never send it elsewhere. No bind, no packet.
        QUdpSocket sock;
        if (!sock.bind(target.localAddress, 0)) {
            qWarning().noquote() << "Not sending WoL packets via" << address.toString() << "- cannot bind to"
                                 << target.localAddress.toString() << "on" << target.nic << ":" << sock.errorString();
            continue;
        }
        if (!WakePlan::bindToPlannedInterface(sock.socketDescriptor(), target)) {
            qWarning().noquote() << "Not sending WoL packets via" << address.toString() << "- cannot bind the socket to"
                                 << target.nic;
            continue;
        }

        // Send to all static ports
        for (quint16 port : STATIC_WOL_PORTS) {
            if (sock.writeDatagram(wolPayload, address, port)) {
                qInfo().nospace().noquote() << "Sent WoL packet to " << name << " via " << address.toString() << ":" << port
                                            << " (" << target.nic << ")";
                success = true;
            }
            else {
                qWarning() << "Send failed:" << sock.error();
            }
        }

        QList<quint16> basePorts;
        if (target.basePort != 0) {
            // If we have a known base port for this address, use only that port
            basePorts.append(target.basePort);
        }
        else {
            // A broadcast/multicast target: try every known HTTP base port of this host
            basePorts.append(basePortSet.values());
        }

        // Send to all dynamic ports using the HTTP port offset(s) for this address
        for (quint16 basePort : basePorts) {
            for (quint16 port : DYNAMIC_WOL_PORTS) {
                port = (port - 47989) + basePort;

                if (sock.writeDatagram(wolPayload, address, port)) {
                    qInfo().nospace().noquote() << "Sent WoL packet to " << name << " via " << address.toString() << ":" << port
                                                << " (" << target.nic << ")";
                    success = true;
                }
                else {
                    qWarning() << "Send failed:" << sock.error();
                }
            }
        }
    }

    return success;
}

NvComputer::ReachabilityType NvComputer::getActiveAddressReachability() const
{
    NvAddress copyOfActiveAddress;

    {
        QReadLocker readLocker(&lock);

        if (activeAddress.isNull()) {
            return ReachabilityType::RI_UNKNOWN;
        }

        // Grab a copy of the active address to avoid having to hold
        // the computer lock while doing socket operations
        copyOfActiveAddress = activeAddress;
    }

    QTcpSocket s;
    s.setProxy(QNetworkProxy::NoProxy);
    if (!LanPolicy::isPermittedConnectionTarget(QHostAddress(copyOfActiveAddress.address()))) {
        return ReachabilityType::RI_UNKNOWN;
    }
    s.connectToHost(copyOfActiveAddress.address(), copyOfActiveAddress.port());
    if (s.waitForConnected(3000)) {
        Q_ASSERT(!s.localAddress().isNull());
        Q_ASSERT(!s.peerAddress().isNull());

        const auto allInterfaces = QNetworkInterface::allInterfaces();
        for (const QNetworkInterface& nic : allInterfaces) {
            // Ensure the interface is up
            if ((nic.flags() & QNetworkInterface::IsUp) == 0) {
                continue;
            }

            const auto allInterfaceAddresses = nic.addressEntries();
            for (const QNetworkAddressEntry& addr : allInterfaceAddresses) {
                if (addr.ip() == s.localAddress()) {
                    qInfo() << "Found matching interface:" << nic.humanReadableName() << nic.hardwareAddress() << nic.flags();

#if QT_VERSION >= QT_VERSION_CHECK(5, 11, 0)
                    qInfo() << "Interface Type:" << nic.type();
                    qInfo() << "Interface MTU:" << nic.maximumTransmissionUnit();

                    if (nic.type() == QNetworkInterface::Virtual ||
                            nic.type() == QNetworkInterface::Ppp) {
                        // Treat PPP and virtual interfaces as likely VPNs
                        return ReachabilityType::RI_VPN;
                    }

                    if (nic.maximumTransmissionUnit() != 0 && nic.maximumTransmissionUnit() < 1500) {
                        // Treat MTUs under 1500 as likely VPNs
                        return ReachabilityType::RI_VPN;
                    }
#endif

                    if (nic.flags() & QNetworkInterface::IsPointToPoint) {
                        // Treat point-to-point links as likely VPNs.
                        // This check detects OpenVPN on Unix-like OSes.
                        return ReachabilityType::RI_VPN;
                    }

#ifdef Q_OS_WINDOWS
                    if (nic.name().startsWith("iftype53_") || nic.name().startsWith("iftype131_")) {
                        // Match by NDIS interface type. These values are Microsoft's recommended values for VPN connections:
                        // https://learn.microsoft.com/en-US/troubleshoot/windows-client/networking/windows-connection-manager-disconnects-wlan#more-information
                        //
                        // The following VPNs use IF_TYPE_PROP_VIRTUAL under Windows:
                        //  - WireguardNT VPNs
                        //  - All WinTun-based VPNs (such as Slack Nebula)
                        //  - OpenVPN with tap-windows6
                        return ReachabilityType::RI_VPN;
                    }
#endif

                    if (nic.hardwareAddress().startsWith("00:FF", Qt::CaseInsensitive)) {
                        // OpenVPN TAP interfaces have a MAC address starting with 00:FF on Windows
                        return ReachabilityType::RI_VPN;
                    }

                    if (nic.humanReadableName().startsWith("ZeroTier")) {
                        // ZeroTier interfaces always start with "ZeroTier"
                        return ReachabilityType::RI_VPN;
                    }

                    if (nic.humanReadableName().contains("VPN")) {
                        // This one is just a final VPN heuristic if all else fails
                        return ReachabilityType::RI_VPN;
                    }

                    // Didn't meet any of our VPN heuristics. Let's see if the peer address is on-link.
                    Q_ASSERT(addr.prefixLength() >= 0);
                    if (addr.prefixLength() >= 0 && s.localAddress().isInSubnet(s.peerAddress(), addr.prefixLength())) {
                        return ReachabilityType::RI_LAN;
                    }

                    // Default to unknown if nothing else matched
                    return ReachabilityType::RI_UNKNOWN;
                }
            }
        }

        qWarning() << "No match found for address:" << s.localAddress();
        return ReachabilityType::RI_UNKNOWN;
    }
    else {
        // If we fail to connect, just pretend that it's not a VPN
        qWarning() << "Unable to check for reachability within 3 seconds";
        return ReachabilityType::RI_UNKNOWN;
    }
}

bool NvComputer::updateAppList(QVector<NvApp> newAppList) {
    if (appList == newAppList) {
        return false;
    }

    // Propagate client-side attributes to the new app list
    for (const NvApp& existingApp : std::as_const(appList)) {
        for (NvApp& newApp : newAppList) {
            if (existingApp.id == newApp.id) {
                newApp.hidden = existingApp.hidden;
                newApp.directLaunch = existingApp.directLaunch;
            }
        }
    }

    appList = newAppList;
    sortAppList();
    return true;
}

NvComputer::SeekMatch NvComputer::seekMatch(const QString& value) const
{
    const QString wanted = value.toLower();
    if (wanted.isEmpty()) {
        return SM_NONE;
    }
    bool nameMatch = false;
    {
        QReadLocker readLocker(&lock);
        // Exact, case-sensitive: the host registry is keyed by the exact UUID, so a host
        // reporting another host's UUID in a different case is a different host
        if (!uuid.isEmpty() && uuid == value) {
            return SM_UUID;
        }
        nameMatch = name.toLower() == wanted;
    }
    if (nameMatch) {
        return SM_NAME_OR_ADDRESS;
    }
    const QVector<NvAddress> addresses = uniqueAddresses();
    for (const NvAddress& addr : addresses) {
        if (addr.address().toLower() == wanted || addr.toString().toLower() == wanted) {
            return SM_NAME_OR_ADDRESS;
        }
    }
    return SM_NONE;
}

NvComputer* NvComputer::bestSeekMatch(const QVector<NvComputer*>& computers, const QString& value, bool uuidOnly)
{
    NvComputer* fallback = nullptr;
    for (NvComputer* computer : computers) {
        if (computer == nullptr) {
            continue;
        }
        const SeekMatch match = computer->seekMatch(value);
        if (match == SM_UUID) {
            return computer;
        }
        if (match == SM_NAME_OR_ADDRESS && fallback == nullptr && !uuidOnly) {
            fallback = computer;
        }
    }
    return fallback;
}

QVector<NvAddress> NvComputer::uniqueAddresses() const
{
    QReadLocker readLocker(&lock);
    QVector<NvAddress> uniqueAddressList;

    // Start with addresses correctly ordered
    uniqueAddressList.append(activeAddress);
    uniqueAddressList.append(localAddress);
    // remoteAddress (a WAN address learned by older versions) is never contacted
    uniqueAddressList.append(ipv6Address);
    uniqueAddressList.append(manualAddress);

    // Prune duplicates (always giving precedence to the first)
    for (int i = 0; i < uniqueAddressList.count(); i++) {
        if (uniqueAddressList[i].isNull() ||
                !LanPolicy::isPermittedConnectionTarget(QHostAddress(uniqueAddressList[i].address()))) {
            uniqueAddressList.remove(i);
            i--;
            continue;
        }
        for (int j = i + 1; j < uniqueAddressList.count(); j++) {
            if (uniqueAddressList[i] == uniqueAddressList[j]) {
                // Always remove the later occurrence
                uniqueAddressList.remove(j);
                j--;
            }
        }
    }

    return uniqueAddressList;
}

bool NvComputer::update(const NvComputer& that)
{
    bool changed = false;

    // Lock us for write and them for read
    QWriteLocker thisLock(&this->lock);
    QReadLocker thatLock(&that.lock);

    // UUID may not change or we're talking to a new PC
    if (!isValidUuid(this->uuid)) {
        this->uuid.clear();
        return false;
    }
    if (!isValidUuid(that.uuid) || this->uuid != that.uuid) {
        return false;
    }

#define ASSIGN_IF_CHANGED(field)       \
    if (this->field != that.field) {   \
        this->field = that.field;      \
        changed = true;                \
    }

#define ASSIGN_IF_CHANGED_AND_NONEMPTY(field) \
    if (!that.field.isEmpty() &&              \
        this->field != that.field) {          \
        this->field = that.field;             \
        changed = true;                       \
    }

#define ASSIGN_IF_CHANGED_AND_NONNULL(field)  \
    if (!that.field.isNull() &&               \
        this->field != that.field) {          \
        this->field = that.field;             \
        changed = true;                       \
    }

    if (!hasCustomName) {
        // Only overwrite the name if it's not custom
        ASSIGN_IF_CHANGED(name);
    }
    ASSIGN_IF_CHANGED_AND_NONEMPTY(macAddress);
    ASSIGN_IF_CHANGED_AND_NONNULL(localAddress);
    ASSIGN_IF_CHANGED_AND_NONNULL(remoteAddress);
    ASSIGN_IF_CHANGED_AND_NONNULL(ipv6Address);
    ASSIGN_IF_CHANGED_AND_NONNULL(manualAddress);
    ASSIGN_IF_CHANGED(activeHttpsPort);
    ASSIGN_IF_CHANGED(externalPort);
    ASSIGN_IF_CHANGED(pairState);
    ASSIGN_IF_CHANGED(serverCodecModeSupport);
    ASSIGN_IF_CHANGED(currentGameId);
    ASSIGN_IF_CHANGED(activeAddress);
    ASSIGN_IF_CHANGED(state);
    ASSIGN_IF_CHANGED(gfeVersion);
    ASSIGN_IF_CHANGED(appVersion);
    ASSIGN_IF_CHANGED(isSupportedServerVersion);
    ASSIGN_IF_CHANGED(isNvidiaServerSoftware);
    ASSIGN_IF_CHANGED(maxLumaPixelsHEVC);
    ASSIGN_IF_CHANGED(gpuModel);
    ASSIGN_IF_CHANGED(sdsVersion);
    ASSIGN_IF_CHANGED(sdsPairingVersion);
    ASSIGN_IF_CHANGED(sdsChannelKdf);
    ASSIGN_IF_CHANGED(sdsCnsa2Required);
    ASSIGN_IF_CHANGED(sdsHostOs);
    ASSIGN_IF_CHANGED(sdsFeatures);
    ASSIGN_IF_CHANGED(sdsEncoders);
    ASSIGN_IF_CHANGED(sdsLosslessBackends);
    ASSIGN_IF_CHANGED(sdsDisplayBackends);
    ASSIGN_IF_CHANGED(sdsDefaultDisplayBackend);
    ASSIGN_IF_CHANGED(sdsSoftwareCodecModeSupport);
    ASSIGN_IF_CHANGED(sdsAdapters);
    ASSIGN_IF_CHANGED(maxPackedWidth);
    ASSIGN_IF_CHANGED(maxPackedHeight);
    ASSIGN_IF_CHANGED(sdsBuildCommit);
    ASSIGN_IF_CHANGED(sdsBuildVersion);
    ASSIGN_IF_CHANGED_AND_NONNULL(serverCert);
    ASSIGN_IF_CHANGED_AND_NONEMPTY(displayModes);

    if (!that.appList.isEmpty()) {
        // updateAppList() handles merging client-side attributes
        updateAppList(that.appList);
    }

    return changed;
}
