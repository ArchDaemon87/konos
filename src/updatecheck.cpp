#include "updatecheck.h"

#include <memory>

#include <QCryptographicHash>
#include "prefs.h"
#include "updatemanifest.h"
#include "version.h"
#include "versioncmp.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QDir>
#include <QFile>
#include <QSaveFile>

UpdateCheck &UpdateCheck::instance()
{
    static UpdateCheck u;
    return u;
}

QString UpdateCheck::currentVersion()
{
    return QStringLiteral(KONOS_VERSION) + (QStringLiteral(KONOS_CHANNEL).isEmpty() ? QString() : "-" KONOS_CHANNEL);
}

int UpdateCheck::compare(const QString &a, const QString &b)
{
    return compareVersions(a, b);
}

bool UpdateCheck::updatedByPacman()
{
    return QFileInfo::exists("/usr/bin/pacman") &&
           QFileInfo(QCoreApplication::applicationFilePath()).canonicalFilePath() == "/usr/bin/konos";
}

bool UpdateCheck::canSelfUpdate()
{
    const QString image = qEnvironmentVariable("APPIMAGE");
    return !image.isEmpty() && QFileInfo(image).isFile() && QFileInfo(QFileInfo(image).absolutePath()).isWritable();
}

void UpdateCheck::installUpdate()
{
    if (!canSelfUpdate() || m_appImageUrl.isEmpty()) {
        emit installed(false, tr("There's no AppImage to download for this release."));
        return;
    }
    if (!m_net)
        m_net = new QNetworkAccessManager(this);
    QNetworkRequest req{QUrl(m_appImageUrl)};
    req.setHeader(QNetworkRequest::UserAgentHeader, "Konos/" + currentVersion());
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(60000);
    // Written next to the running AppImage, then renamed over it: the running
    // copy stays intact (Linux keeps the old file open) until Konos restarts.
    const QString target = qEnvironmentVariable("APPIMAGE");
    auto *file = new QSaveFile(target, this);
    if (!file->open(QIODevice::WriteOnly)) {
        emit installed(false, tr("Can't write next to %1.").arg(target));
        file->deleteLater();
        return;
    }
    QNetworkReply *reply = m_net->get(req);
    // Checked before the new file replaces the old one: its size and SHA-256
    // must match what the release manifest lists, and it must be a program.
    auto hash = std::make_shared<QCryptographicHash>(QCryptographicHash::Sha256);
    auto got = std::make_shared<qint64>(0);
    auto head = std::make_shared<QByteArray>();
    auto take = [file, hash, got, head](const QByteArray &data) {
        file->write(data);
        hash->addData(data);
        *got += data.size();
        if (head->size() < 4)
            head->append(data.left(4 - head->size()));
    };
    connect(reply, &QNetworkReply::readyRead, file, [reply, take] { take(reply->readAll()); });
    connect(reply, &QNetworkReply::downloadProgress, this, [this](qint64 got, qint64 total) {
        if (total > 0)
            emit progress(int(got * 100 / total));
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, file, target, take, hash, got, head] {
        reply->deleteLater();
        file->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            file->cancelWriting();
            emit installed(false, tr("The download failed (%1).").arg(reply->errorString()));
            return;
        }
        take(reply->readAll());
        QString problem;
        if (!head->startsWith("\x7f" "ELF"))
            problem = tr("it isn't a program");
        else if (m_appImageSize >= 0 && *got != m_appImageSize)
            problem = tr("it's %1 bytes instead of %2").arg(*got).arg(m_appImageSize);
        else if (!m_appImageSha256.isEmpty() && hash->result().toHex() != m_appImageSha256.toLatin1())
            problem = tr("its checksum doesn't match the release's");
        if (!problem.isEmpty()) {
            file->cancelWriting();
            emit installed(false, tr("The download was damaged (%1), so it wasn't installed. "
                                     "Your current Konos is untouched; try again later.").arg(problem));
            return;
        }
        if (!file->commit()) {
            emit installed(false, tr("Couldn't replace %1.").arg(target));
            return;
        }
        QFile::setPermissions(target, QFile::permissions(target) | QFile::ExeOwner | QFile::ExeGroup | QFile::ExeOther);
        emit installed(true, {});
    });
}

void UpdateCheck::checkAutomatically()
{
    if (!prefs().flag("updates/check"))
        return;
    const qint64 last = prefs().get("updates/lastCheck").toLongLong();
    if (QDateTime::currentSecsSinceEpoch() - last < 20 * 3600)
        return;
    run(false);
}

void UpdateCheck::checkNow()
{
    run(true);
}

void UpdateCheck::run(bool manual)
{
    if (m_running)
        return;
    m_running = true;
    if (!m_net)
        m_net = new QNetworkAccessManager(this);
    QNetworkRequest req{QUrl(QStringLiteral(KONOS_UPDATE_URL))};
    req.setHeader(QNetworkRequest::UserAgentHeader, "Konos/" + currentVersion());
    req.setTransferTimeout(15000);
    QNetworkReply *reply = m_net->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, manual] {
        reply->deleteLater();
        m_running = false;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 404) { // nothing has been published yet
            emit finished(false, {}, {}, tr("No releases have been published yet."), manual);
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            emit finished(false, {}, {}, tr("Couldn't reach the download server (%1).").arg(reply->errorString()), manual);
            return;
        }
        UpdateManifest manifest;
        if (!parseUpdateManifest(reply->readAll(), manifest)) {
            emit finished(false, {}, {}, tr("The update information couldn't be read."), manual);
            return;
        }
        prefs().set("updates/lastCheck", QDateTime::currentSecsSinceEpoch());
        m_appImageUrl = manifest.appImageUrl;
        m_appImageSize = manifest.appImageSize;
        m_appImageSha256 = manifest.appImageSha256;
        emit finished(compare(manifest.version, currentVersion()) > 0, manifest.version, manifest.page, {}, manual);
    });
}
