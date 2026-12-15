#pragma once

#include "nvhttp.h"
#include "nvaddress.h"

#include <QThread>
#include <QReadWriteLock>
#include <QSettings>
#include <QRunnable>

class CopySafeReadWriteLock : public QReadWriteLock
{
public:
    CopySafeReadWriteLock() = default;

    // Don't actually copy the QReadWriteLock
    CopySafeReadWriteLock(const CopySafeReadWriteLock&) : QReadWriteLock() {}
    CopySafeReadWriteLock& operator=(const CopySafeReadWriteLock &) { return *this; }
};

class NvHostAdapter
{
public:
    bool operator==(const NvHostAdapter& other) const
    {
        return id == other.id &&
               name == other.name &&
               pciSlot == other.pciSlot &&
               isDefault == other.isDefault &&
               isCaptureDefault == other.isCaptureDefault;
    }

    QString id;
    QString name;
    QString pciSlot;
    bool isDefault = false;
    bool isCaptureDefault = false;
};

class NvComputer
{
    friend class PcMonitorThread;
    friend class ComputerManager;
    friend class PendingQuitTask;

private:
    void sortAppList();

    bool updateAppList(QVector<NvApp> newAppList);

    bool pendingQuit;

public:
    NvComputer() = default;

    // Caller is responsible for synchronizing read access to the other host
    NvComputer(const NvComputer&) = default;

    // Caller is responsible for synchronizing read access to the other host
    NvComputer& operator=(const NvComputer &) = default;

    explicit NvComputer(NvHTTP& http, QString serverInfo);

    explicit NvComputer(QSettings& settings);

    // Hex digits and dashes, starting with a hex digit, at most 64 characters
    static bool
    isValidUuid(const QString& uuid);

    // Host names come from the host (serverinfo) and are shown in the UI. Removes markup
    // characters ('<', '>', '&'), control and invisible format characters (including bidi
    // overrides), collapses whitespace and caps the length at kMaxHostNameLength.
    static QString
    sanitizeHostName(const QString& name);

    // The same rules for any other host-supplied string that reaches the UI (GPU adapter
    // names, app names), with its own length cap.
    static QString
    sanitizeHostString(const QString& value, int maxLength);

    // Host feature/encoder tokens: lower-case [a-z0-9_.-], 1..32 characters; anything else
    // is dropped.
    static bool
    isSafeHostToken(const QString& token);

    static constexpr int kMaxHostNameLength = 64;
    static constexpr int kMaxHostLabelLength = 128;

    void
    setRemoteAddress(QHostAddress);

    bool
    update(const NvComputer& that);

    bool
    wake() const;

    enum ReachabilityType
    {
        RI_UNKNOWN,
        RI_LAN,
        RI_VPN,
    };

    ReachabilityType
    getActiveAddressReachability() const;

    QVector<NvAddress>
    uniqueAddresses() const;

    // How a host name, address or UUID given on the command line identifies this computer
    // (SM_UUID: the exact UUID, case-sensitive; names and addresses ignore case)
    enum SeekMatch
    {
        SM_NONE,
        SM_NAME_OR_ADDRESS,
        SM_UUID,
    };

    SeekMatch
    seekMatch(const QString& value) const;

    // The computer `value` identifies: an exact (case-sensitive) UUID match wins over a name or
    // address match, so a host cannot take over another host's stream window by naming itself
    // after that host's UUID. Otherwise the first name or address match, or nullptr. With
    // uuidOnly (stream windows) only an exact UUID match counts.
    static NvComputer*
    bestSeekMatch(const QVector<NvComputer*>& computers, const QString& value, bool uuidOnly = false);

    void
    serialize(QSettings& settings, bool serializeApps) const;

    // Caller is responsible for synchronizing read access to both hosts
    bool
    isEqualSerialized(const NvComputer& that) const;

    enum PairState
    {
        PS_UNKNOWN,
        PS_PAIRED,
        PS_NOT_PAIRED
    };

    enum ComputerState
    {
        CS_UNKNOWN,
        CS_ONLINE,
        CS_OFFLINE
    };

    // Ephemeral traits
    ComputerState state;
    PairState pairState;
    NvAddress activeAddress;
    uint16_t activeHttpsPort;
    int currentGameId;
    QString gfeVersion;
    QString appVersion;
    QVector<NvDisplayMode> displayModes;
    int maxLumaPixelsHEVC;
    int serverCodecModeSupport;
    QString gpuModel;
    bool isSupportedServerVersion;
    // secure-desktop-stream: <sdsVersion>/<sdsHostOs>/<sdsFeatures>/<sdsEncoders>/<sdsAdapters>/<sdsPacked444MaxSize> from serverinfo (DESIGN 3.1)
    int sdsVersion = 0;
    int sdsPairingVersion = 0;
    bool sdsChannelKdf = false;
    bool sdsCnsa2Required = false;
    QString sdsHostOs;
    QStringList sdsFeatures;
    QStringList sdsEncoders;
    QStringList sdsLosslessBackends;
    QStringList sdsDisplayBackends;
    QString sdsDefaultDisplayBackend;
    int sdsSoftwareCodecModeSupport = 0;
    QVector<NvHostAdapter> sdsAdapters;
    int maxPackedWidth = 0;
    int maxPackedHeight = 0;
    QString sdsBuildCommit;
    QString sdsBuildVersion;

    bool hasSdsFeature(const QString& feature) const
    {
        return sdsFeatures.contains(feature);
    }

    // Best-effort host OS name ("linux", "windows", "macos", or "unknown")
    QString resolvedHostOs() const
    {
        if (!sdsHostOs.isEmpty()) {
            return sdsHostOs;
        }
        if (isNvidiaServerSoftware || sdsLosslessBackends.contains(QStringLiteral("d3d11"))) {
            return QStringLiteral("windows");
        }
        if (!sdsDisplayBackends.isEmpty() || sdsLosslessBackends.contains(QStringLiteral("vulkan"))) {
            return QStringLiteral("linux");
        }
        if (sdsLosslessBackends.contains(QStringLiteral("metal"))) {
            return QStringLiteral("macos");
        }
        return QStringLiteral("unknown");
    }

    // Persisted traits
    NvAddress localAddress;
    NvAddress remoteAddress;
    NvAddress ipv6Address;
    NvAddress manualAddress;
    QByteArray macAddress;
    QString name;
    bool hasCustomName;
    QString uuid;
    QSslCertificate serverCert;
    QVector<NvApp> appList;
    bool isNvidiaServerSoftware;
    // Remember to update isEqualSerialized() when adding fields here!

    // Synchronization
    mutable CopySafeReadWriteLock lock;

private:
    uint16_t externalPort;
};
