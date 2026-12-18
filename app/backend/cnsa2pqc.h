#pragma once

#include <QByteArray>
#include <QSslCertificate>
#include <QString>

namespace Cnsa2Pqc
{

struct VerifiedPqcManifest
{
    QByteArray certSha384;
    QByteArray mlKem1024Pk;
    QByteArray x25519Pk;
    QByteArray mlDsa87Pk;
    QByteArray ed25519Pk;
    QByteArray slhDsaPk;
};

enum class ManifestParseStatus
{
    NotPresent,
    Verified,
    Invalid
};

bool isRuntimeSupported();

ManifestParseStatus parseAndVerifyManifest(const QString& serverInfoXml,
                                             const QSslCertificate& pinnedCert,
                                             VerifiedPqcManifest& out,
                                             QString* outError = nullptr);

bool encapsulateSessionKem(const VerifiedPqcManifest& manifest,
                           const QByteArray& rawRikey32,
                           const QByteArray& rikeyHexAscii,
                           QString& outSdsKemCt,
                           QByteArray& outCombinedKey32);

}
