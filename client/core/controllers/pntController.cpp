#include "pntController.h"
#include "core/utils/pntLatency.h"

#include "ui/controllers/systemController.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFutureWatcher>
#include <QHash>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>
#ifdef Q_OS_WIN
    #include <qt_windows.h>
#endif
#include <algorithm>
#include <memory>
#ifdef Q_OS_ANDROID
    #include <QJniObject>
    #include "platforms/android/android_controller.h"
#endif

PntController::PntController(SecureQSettings *settings, SecureServersRepository *servers,
                             SecureAppSettingsRepository *appSettings, ImportController *importer,
                             ConnectionController *connection, QObject *parent)
    : QObject(parent),
      m_settings(settings),
      m_servers(servers),
      m_appSettings(appSettings),
      m_importer(importer),
      m_connection(connection)
{
#ifdef Q_OS_WIN
    m_process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *arguments) {
        arguments->flags |= CREATE_NO_WINDOW;
        arguments->startupInfo->dwFlags |= STARTF_USESHOWWINDOW;
        arguments->startupInfo->wShowWindow = SW_HIDE;
    });
#endif
    m_profile = QJsonDocument::fromJson(m_settings->value("Pnt/profile").toByteArray()).object();
    loadNotifications();
    m_notificationsTimer.setInterval(30000);
    connect(&m_notificationsTimer, &QTimer::timeout, this, &PntController::refreshNotifications);
    m_notificationsTimer.start();
    QTimer::singleShot(0, this, &PntController::refreshNotifications);
    m_currentServer = m_settings->value("Pnt/serverId").toString();
    m_selectedServer = m_settings->value("Pnt/serverName").toString();
    m_vpnAddress = m_settings->value("Pnt/vpnAddress").toString();
    m_serverHost = m_settings->value("Pnt/serverHost").toString();
    m_appSettings->setUseAmneziaDns(false);
    m_appSettings->setPrimaryDns("1.1.1.1");
    m_appSettings->setSecondaryDns("1.0.0.1");
    connect(m_connection, &ConnectionController::bytesChanged, this, [this](quint64 received, quint64 sent) {
        m_received += received;
        m_sent += sent;
    });
    m_statsTimer.setInterval(1000);
    connect(&m_statsTimer, &QTimer::timeout, this, [this]() {
        const auto elapsed = qMax<qint64>(1, m_sampleTime.restart());
        m_receiveSpeed = (m_received >= m_previousReceived ? m_received - m_previousReceived : 0) * 1000 / elapsed;
        m_sendSpeed = (m_sent >= m_previousSent ? m_sent - m_previousSent : 0) * 1000 / elapsed;
        m_previousReceived = m_received;
        m_previousSent = m_sent;
        if (++m_statsTick % 15 == 0)
            refreshStatistics();
        if (m_statsTick % 30 == 0)
            refreshExternalAddress();
#ifndef Q_OS_ANDROID
        if (m_statsTick % 60 == 0)
            refreshSplitPolicy();
#endif
        if (m_statsTick % 5 == 0)
            refreshPing();
        emit changed();
    });
    connect(&m_process, &QProcess::readyReadStandardOutput, this, &PntController::readOutput);
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            fail(tr("Файл транспорта PNT отсутствует или не запускается."));
    });
    connect(&m_process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus) {
        readOutput();
        if (m_action == "connect" && m_sessionStarted) {
            m_connection->closeConnection();
            m_sessionStarted = false;
            clearSplitPolicy();
            if (code != 0)
                m_status = tr("Соединение транспорта PNT прервано.");
        } else if (m_action == "connect" && m_busy && !m_splitReconnect) {
            ++m_generation;
            clearSplitPolicy();
            if (code != 0)
                m_status = tr("Соединение транспорта PNT прервано.");
        }
        m_busy = false;
        emit changed();
    });
#ifdef Q_OS_ANDROID
    connect(AndroidController::instance(), &AndroidController::pntAuditUpdate, this, [this](const QString &message) {
        if (hasProfile() && !m_connection->isConnected()) {
            m_status = auditUpdateMessage(message);
            emit changed();
        }
    }, Qt::QueuedConnection);
#endif
    connect(m_connection, &ConnectionController::connectionStateChanged, this, [this](Vpn::ConnectionState state) {
        if (m_splitReconnect && (state == Vpn::Disconnected || state == Vpn::Error)) {
            m_splitReconnect = false;
            const auto generation = m_generation;
            QTimer::singleShot(0, this, [this, generation]() {
                if (generation == m_generation)
                    start("connect", m_currentServer);
            });
        }
        if (state == Vpn::Connected) {
            m_sampleTime.start();
            m_statsTimer.start();
            refreshStatistics();
            refreshPing();
            QTimer::singleShot(1000, this, &PntController::refreshExternalAddress);
        } else {
            m_statsTimer.stop();
            m_receiveSpeed = m_sendSpeed = 0;
        }
#ifdef Q_OS_ANDROID
        if (hasProfile() && state == Vpn::Connected) {
            if (m_sessionServer.isEmpty()) {
                const auto server = m_servers->defaultServerId();
                if (const auto config = m_servers->serverJsonById(server); config && config->contains("pnt")) {
                    m_sessionServer = server;
                    m_splitPolicy = config->value("pnt").toObject().value("splitPolicy").toObject();
                }
            }
            m_sessionStarted = true;
            m_status = tr("Подключено");
            emit changed();
        }
#endif
        if (m_sessionStarted && (state == Vpn::Disconnected || state == Vpn::Error)) {
            m_sessionStarted = false;
            clearSplitPolicy();
            stopAgent();
            m_status = state == Vpn::Error ? tr("Ошибка VPN-соединения.") : tr("Отключено");
            emit changed();
        }
    });
}

PntController::~PntController()
{
    stopAgent();
}
bool PntController::hasProfile() const
{
    return !m_profile.isEmpty();
}

QString PntController::notificationsKey() const
{
    if (!hasProfile())
        return {};
    return "Pnt/notifications/" + m_profile.value("cluster").toString() + "/" + m_profile.value("clientId").toString();
}

int PntController::unreadNotifications() const
{
    return static_cast<int>(std::count_if(m_notifications.cbegin(), m_notifications.cend(), [](const QVariant &notice) {
        return !notice.toMap().value("read").toBool();
    }));
}

void PntController::loadNotifications()
{
    m_notificationsCursor.clear();
    m_notificationsStatus.clear();
    const auto key = notificationsKey();
    m_notifications = key.isEmpty() ? QVariantList()
                                    : QJsonDocument::fromJson(m_settings->value(key).toByteArray()).array().toVariantList();
    emit notificationsChanged();
}

void PntController::saveNotifications()
{
    m_settings->setValue(notificationsKey(), QJsonDocument(QJsonArray::fromVariantList(m_notifications)).toJson(QJsonDocument::Compact));
}

void PntController::setNotificationsOpen(bool open)
{
    m_notificationsOpen = open;
    if (!open)
        return;
    if (unreadNotifications() > 0) {
        for (auto &entry : m_notifications) {
            auto notice = entry.toMap();
            notice["read"] = true;
            entry = notice;
        }
        saveNotifications();
        emit notificationsChanged();
    }
    refreshNotifications();
}

void PntController::refreshNotifications()
{
    const auto key = notificationsKey();
    if (key.isEmpty() || m_notificationsPending)
        return;
    m_notificationsPending = true;
    m_notificationsStatus = tr("Получение уведомлений…");
    emit notificationsChanged();
    const auto payload = QJsonDocument(QJsonObject { { "action", "notifications" }, { "profile", m_profile },
                                                     { "cursor", m_notificationsCursor } }).toJson(QJsonDocument::Compact);
    requestBackground(payload, [this, key](const QByteArray &response) { acceptNotifications(key, response); });
}

void PntController::requestBackground(const QByteArray &payload, std::function<void(QByteArray)> complete)
{
#ifdef Q_OS_ANDROID
    auto watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [watcher, complete]() {
        complete(watcher->result().toUtf8());
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run([payload]() {
        const auto input = QJniObject::fromString(QString::fromUtf8(payload));
        return QJniObject::callStaticObjectMethod("org/amnezia/vpn/PntTransport", "request",
                                                  "(Ljava/lang/String;)Ljava/lang/String;", input.object<jstring>()).toString();
    }));
#else
    auto process = new QProcess(this);
#ifdef Q_OS_WIN
    process->setCreateProcessArgumentsModifier(m_process.createProcessArgumentsModifier());
#endif
    connect(process, &QProcess::started, this, [process, payload]() {
        process->write(payload + '\n');
        process->closeWriteChannel();
    });
    connect(process, &QProcess::errorOccurred, this, [process, complete](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            complete({ });
            process->deleteLater();
        }
    });
    connect(process, &QProcess::finished, this, [process, complete]() {
        complete(process->readAllStandardOutput());
        process->deleteLater();
    });
    QTimer::singleShot(35000, process, &QProcess::kill);
    process->start(QDir(QCoreApplication::applicationDirPath()).filePath("pnt-transport.exe"), { "_vpn-client" });
#endif
}

void PntController::acceptNotifications(const QString &key, const QByteArray &response)
{
    m_notificationsPending = false;
    if (key != notificationsKey()) {
        refreshNotifications();
        return;
    }
    const auto result = QJsonDocument::fromJson(response).object();
    const auto cursor = result.value("cursor").toString();
    if (cursor.isEmpty() || !result.value("notifications").isArray()) {
        m_notificationsStatus = tr("Не удалось получить уведомления.");
        emit notificationsChanged();
        return;
    }
    QSet<QString> received;
    for (const auto &entry : m_notifications)
        received.insert(entry.toMap().value("id").toString());
    bool added = false;
    for (const auto &entry : result.value("notifications").toArray()) {
        auto notice = entry.toObject().toVariantMap();
        const auto id = notice.value("id").toString();
        if (id.isEmpty() || received.contains(id))
            continue;
        received.insert(id);
        notice["read"] = m_notificationsOpen;
        m_notifications.append(notice);
        added = true;
    }
    if (added) {
        std::sort(m_notifications.begin(), m_notifications.end(), [](const QVariant &left, const QVariant &right) {
            const auto first = left.toMap(), second = right.toMap();
            const auto firstDate = first.value("created").toLongLong(), secondDate = second.value("created").toLongLong();
            return firstDate == secondDate ? first.value("id").toString() > second.value("id").toString() : firstDate > secondDate;
        });
        saveNotifications();
    }
    m_notificationsStatus.clear();
    const bool more = result.value("more").toBool() && cursor != m_notificationsCursor;
    m_notificationsCursor = cursor;
    emit notificationsChanged();
    if (more)
        QTimer::singleShot(0, this, &PntController::refreshNotifications);
}
bool PntController::busy() const
{
    return m_busy;
}
QString PntController::status() const
{
    return m_status;
}
QString PntController::splitPolicyMode() const
{
    return m_splitPolicy.value("mode").toString();
}

QStringList PntController::splitPolicyTargets() const
{
    QStringList result;
    for (const auto &target : m_splitPolicy.value("targets").toArray())
        result.append(target.toString());
    return result;
}

void PntController::clearSplitPolicy()
{
    m_splitPolicy = { };
    m_splitRoutes.clear();
    m_splitLookupPending = false;
    m_splitReconnect = false;
}

void PntController::resolveSplitPolicy(const QJsonObject &policy, std::function<void(QStringList, QString)> complete)
{
    const auto mode = policy.value("mode");
    if (mode.isUndefined() || mode.isNull()) {
        complete({ }, { });
        return;
    }
    const auto targets = policy.value("targets").toArray();
    if ((mode != QStringLiteral("all-except") && mode != QStringLiteral("only-listed"))
        || policy.value("changeId").toString().isEmpty() || targets.isEmpty() || targets.size() > 256) {
        complete({ }, tr("VPN-сервер вернул неподдерживаемые правила раздельного туннелирования."));
        return;
    }

    struct Lookup
    {
        QSet<QString> routes;
        QHash<int, QString> requests;
        std::function<void(QStringList, QString)> complete;
    };
    auto lookup = std::make_shared<Lookup>();
    lookup->complete = std::move(complete);
    const auto finish = [lookup](const QString &error) {
        if (!lookup->complete)
            return;
        for (auto id : lookup->requests.keys())
            QHostInfo::abortHostLookup(id);
        auto callback = std::move(lookup->complete);
        auto routes = lookup->routes.values();
        routes.sort();
        callback(routes, error);
    };
    const QRegularExpression domainPattern(
            QStringLiteral(R"(^(?:[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?\.)+[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?$)"));
    for (const auto &entry : targets) {
        const auto target = entry.toString();
        const auto subnet = QHostAddress::parseSubnet(target);
        if (!subnet.first.isNull()) {
            lookup->routes.insert(subnet.first.toString() + '/' + QString::number(subnet.second));
        } else if (target.size() <= 253 && domainPattern.match(target).hasMatch()) {
            int id = QHostInfo::lookupHost(target + '.', this, [this, lookup, finish, target](const QHostInfo &host) {
                if (!lookup->complete)
                    return;
                lookup->requests.remove(host.lookupId());
                bool resolved = false;
                for (const auto &address : host.addresses()) {
                    if (address.protocol() != QAbstractSocket::IPv4Protocol
                        && address.protocol() != QAbstractSocket::IPv6Protocol)
                        continue;
                    lookup->routes.insert(address.toString()
                                          + (address.protocol() == QAbstractSocket::IPv4Protocol ? "/32" : "/128"));
                    resolved = true;
                }
                if (host.error() != QHostInfo::NoError || !resolved)
                    finish(tr("Не удалось разрешить обязательный домен %1.").arg(target));
                else if (lookup->requests.isEmpty())
                    finish({ });
            });
            lookup->requests.insert(id, target);
        } else {
            finish(tr("VPN-сервер вернул некорректный адрес в правилах раздельного туннелирования."));
            return;
        }
    }
    if (lookup->requests.isEmpty())
        finish({ });
    else
        QTimer::singleShot(12000, this, [this, lookup, finish]() {
            if (!lookup->requests.isEmpty())
                finish(tr("Истекло время разрешения обязательных доменов."));
        });
}

void PntController::refreshSplitPolicy()
{
    if (m_splitLookupPending || !m_sessionStarted || !m_connection->isConnected() || splitPolicyMode().isEmpty())
        return;
    const auto targets = splitPolicyTargets();
    if (std::all_of(targets.cbegin(), targets.cend(),
                    [](const QString &target) { return !QHostAddress::parseSubnet(target).first.isNull(); }))
        return;
    m_splitLookupPending = true;
    const auto generation = m_generation;
    resolveSplitPolicy(m_splitPolicy, [this, generation](const QStringList &routes, const QString &error) {
        if (generation != m_generation)
            return;
        m_splitLookupPending = false;
        if (!m_sessionStarted || !m_connection->isConnected())
            return;
        if (!error.isEmpty()) {
            fail(error);
            return;
        }
        if (routes == m_splitRoutes)
            return;
        m_splitReconnect = true;
        m_sessionStarted = false;
        m_busy = true;
        m_status = tr("Обновление маршрутов VPN…");
        m_connection->closeConnection();
        emit changed();
    });
}
QString PntController::selectedServer() const
{
    return m_selectedServer;
}
QVariantList PntController::servers() const
{
    return m_catalog;
}

QString PntController::handshake() const
{
    return m_handshake > 0 ? tr("%1 сек. назад").arg(qMax<qint64>(0, QDateTime::currentSecsSinceEpoch() - m_handshake))
                           : tr("Ожидание");
}

QString PntController::ping() const
{
    const auto format = [](qint64 value) { return value < 0 ? QString::fromUtf8("—") : QString::number(value) + "ms"; };
    return format(m_serverPing) + "/" + format(m_internetPing);
}

void PntController::refreshPing()
{
    if (!m_connection->isConnected() || m_pingPending)
        return;
    m_pingPending = true;
    const auto generation = m_generation;
    const auto host = m_serverHost;
    auto watcher = new QFutureWatcher<QPair<qint64, qint64>>(this);
    connect(watcher, &QFutureWatcher<QPair<qint64, qint64>>::finished, this, [this, watcher, generation]() {
        m_pingPending = false;
        const auto result = watcher->result();
        watcher->deleteLater();
        if (generation != m_generation || !m_connection->isConnected())
            return;
        m_serverPing = result.first;
        m_internetPing = result.second;
        emit changed();
    });
    watcher->setFuture(QtConcurrent::run(
            [host]() { return QPair<qint64, qint64> { PntLatency::measure(host), PntLatency::measure("1.1.1.1") }; }));
}
void PntController::refreshCatalogPings()
{
    const auto generation = ++m_catalogGeneration;
    for (const auto &item : m_catalog) {
        const auto server = item.toMap();
        const auto id = server.value("id").toString();
        const auto host = server.value("ip").toString();
        auto watcher = new QFutureWatcher<qint64>(this);
        connect(watcher, &QFutureWatcher<qint64>::finished, this, [this, watcher, generation, id]() {
            const auto ping = watcher->result();
            watcher->deleteLater();
            if (generation != m_catalogGeneration)
                return;
            for (auto &item : m_catalog) {
                auto server = item.toMap();
                if (server.value("id").toString() == id) {
                    server["pingMs"] = ping;
                    item = server;
                    emit changed();
                    break;
                }
            }
        });
        watcher->setFuture(QtConcurrent::run([host]() { return PntLatency::measure(host); }));
    }
}

QString PntController::connectionMode() const
{
    auto mode = m_connectionMode;
#ifdef Q_OS_ANDROID
    const auto current =
            QJniObject::callStaticObjectMethod("org/amnezia/vpn/PntTransport", "connectionMode", "()Ljava/lang/String;")
                    .toString();
    if (!current.isEmpty())
        mode = current;
#endif
    return mode == "relay" ? tr("Транспорт") : mode == "direct" ? tr("Прямое") : tr("Определение…");
}
QString PntController::received() const
{
    return QLocale().formattedDataSize(m_received);
}
QString PntController::sent() const
{
    return QLocale().formattedDataSize(m_sent);
}
QString PntController::receiveSpeed() const
{
    return QLocale().formattedDataSize(m_receiveSpeed) + tr("/с");
}
QString PntController::sendSpeed() const
{
    return QLocale().formattedDataSize(m_sendSpeed) + tr("/с");
}

void PntController::refreshExternalAddress()
{
    if (!m_connection->isConnected() || m_ipPending)
        return;
    m_ipPending = true;
    m_network.clearConnectionCache();
    QNetworkRequest request(QUrl("https://api.ipify.org"));
    request.setTransferTimeout(8000);
    auto reply = m_network.get(request);
    const auto generation = m_generation;
    connect(reply, &QNetworkReply::finished, this, [this, reply, generation]() {
        m_ipPending = false;
        const auto text = QString::fromUtf8(reply->readAll()).trimmed();
        QHostAddress address;
        if (generation == m_generation && m_connection->isConnected()) {
            m_externalAddress = reply->error() == QNetworkReply::NoError && address.setAddress(text) ? address.toString()
                                                                                                     : tr("Недоступен");
            emit changed();
        }
        reply->deleteLater();
    });
}

void PntController::refreshStatistics()
{
#ifdef Q_OS_ANDROID
    if (!m_connection->isConnected() || m_currentServer.isEmpty() || m_statsPending)
        return;
    m_statsPending = true;
    const auto generation = m_generation;
    const auto payload = QString::fromUtf8(
            QJsonDocument(QJsonObject { { "action", "stats" },
                                        { "profile", m_profile },
                                        { "server", m_currentServer },
                                        { "deviceEpoch", m_settings->value("Pnt/deviceEpoch").toString() } })
                    .toJson(QJsonDocument::Compact));
    auto watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, generation]() {
        m_statsPending = false;
        const auto result = QJsonDocument::fromJson(watcher->result().toUtf8()).object();
        watcher->deleteLater();
        if (generation != m_generation || !m_connection->isConnected())
            return;
        if (result.contains("handshake"))
            m_handshake = result.value("handshake").toInteger();
        emit changed();
    });
    watcher->setFuture(QtConcurrent::run([payload]() {
        const auto input = QJniObject::fromString(payload);
        return QJniObject::callStaticObjectMethod("org/amnezia/vpn/PntTransport", "request",
                                                  "(Ljava/lang/String;)Ljava/lang/String;", input.object<jstring>())
                .toString();
    }));
#endif
}

void PntController::importProfile(const QUrl &url)
{
    if (hasProfile() || m_busy)
        return;
    QByteArray data;
    const auto fileName = url.isLocalFile() ? url.toLocalFile() : url.toString();
    if (!SystemController::readFile(fileName, data) || data.size() > 1048576) {
        fail(tr("Не удалось прочитать профиль PNT."));
        return;
    }
    QJsonParseError error;
    m_pendingProfile = QJsonDocument::fromJson(data, &error).object();
    if (error.error != QJsonParseError::NoError || m_pendingProfile.isEmpty()) {
        fail(tr("Некорректный профиль PNT."));
        return;
    }
    m_pendingProfile.remove("discoveredEntrypoints");
    start("import");
}

void PntController::loadServers()
{
    if (!hasProfile() || m_busy || m_sessionStarted)
        return;
    m_status = tr("Получение доступных серверов…");
    start("catalog");
}

bool PntController::updateCatalogLoads(const QJsonObject &result)
{
    QHash<QString, int> percentages;
    for (const auto &entry : result.value("loads").toArray()) {
        const auto sample = entry.toObject();
        const auto node = sample.value("node").toString();
        const auto percent = sample.value("percent").toInt(-1);
        if (!node.isEmpty() && percent >= 0 && percent <= 100 && sample.value("sampledAt").toInteger() > 0)
            percentages.insert(node, percent);
    }

    bool updated = false;
    for (auto &entry : m_catalog) {
        auto server = entry.toMap();
        const auto percent = percentages.value(server.value("id").toString(), -1);
        if (server.value("loadPercent", -1).toInt() != percent) {
            server["loadPercent"] = percent;
            entry = server;
            updated = true;
        }
    }
    return updated;
}

void PntController::refreshServerLoads()
{
    if (!m_catalogLoadRequest.isValid() || m_catalog.isEmpty() || m_busy || m_sessionStarted)
        return;

    if (m_catalogLoadSample.isValid() && m_catalogLoadSample.hasExpired(20000)) {
        m_catalogLoadSample.invalidate();
        if (updateCatalogLoads({ }))
            emit changed();
    }
    if (m_catalogLoadsPending || !m_catalogLoadRequest.hasExpired(10000))
        return;

    m_catalogLoadsPending = true;
    m_catalogLoadRequest.restart();
    const auto generation = m_catalogGeneration;
    const auto payload = QJsonDocument(QJsonObject { { "action", "catalog" }, { "profile", m_profile } }).toJson(QJsonDocument::Compact);
    requestBackground(payload, [this, generation](const QByteArray &response) {
        m_catalogLoadsPending = false;
        if (generation != m_catalogGeneration)
            return;
        const auto result = QJsonDocument::fromJson(response).object();
        if (!result.value("loads").isArray())
            return;
        m_catalogLoadSample.start();
        if (updateCatalogLoads(result))
            emit changed();
    });
}

void PntController::connectServer(const QString &id)
{
    if (m_busy || m_sessionStarted)
        return;
    const auto found = std::find_if(m_catalog.cbegin(), m_catalog.cend(),
                                    [&id](const QVariant &item) { return item.toMap().value("id").toString() == id; });
    if (found == m_catalog.cend())
        return;
    m_selectedServer = found->toMap().value("name").toString();
    m_serverHost = found->toMap().value("ip").toString();
    m_settings->setValue("Pnt/serverHost", m_serverHost);
    m_serverPing = m_internetPing = -1;
    m_currentServer = id;
    m_connectionMode = "direct";
    m_settings->setValue("Pnt/serverId", id);
    m_settings->setValue("Pnt/serverName", m_selectedServer);
    m_handshake = 0;
    m_received = m_sent = m_previousReceived = m_previousSent = 0;
    m_receiveSpeed = m_sendSpeed = 0;
    m_statsTick = 0;
    m_externalAddress.clear();
    m_vpnAddress.clear();
    m_status = tr("Подготовка VPN-соединения…");
    start("connect", id);
}

void PntController::disconnectVpn()
{
    m_sessionStarted = false;
    clearSplitPolicy();
    m_connection->closeConnection();
    stopAgent();
    m_busy = false;
    m_status = tr("Отключено");
    emit changed();
}

void PntController::resetProfile()
{
    if (m_busy || m_sessionStarted)
        return;
    if (hasProfile())
        m_settings->remove(notificationsKey());
    m_settings->remove("Pnt/profile");
    m_settings->remove("Pnt/serverId");
    m_settings->remove("Pnt/serverName");
    m_settings->remove("Pnt/vpnAddress");
    m_profile = { };
    loadNotifications();
    ++m_catalogGeneration;
    m_catalog.clear();
    m_selectedServer.clear();
    m_currentServer.clear();
    m_vpnAddress.clear();
    m_externalAddress.clear();
    if (!m_sessionServer.isEmpty())
        m_servers->removeServer(m_sessionServer);
    m_sessionServer.clear();
    m_status.clear();
    emit changed();
}

void PntController::start(const QString &action, const QString &server)
{
    stopAgent();
    m_action = action;
    m_output.clear();
    m_busy = true;
    QJsonObject request { { "action", action }, { "profile", action == "import" ? m_pendingProfile : m_profile } };
    if (action == "connect") {
        clearSplitPolicy();
        request["splitPolicyVersion"] = 1;
    }
    if (!server.isEmpty())
        request["server"] = server;
#ifdef Q_OS_ANDROID
    const auto generation = ++m_generation;
    const auto payload = QString::fromUtf8(QJsonDocument(request).toJson(QJsonDocument::Compact));
    auto watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, generation]() {
        const auto response = watcher->result();
        watcher->deleteLater();
        if (generation != m_generation)
            return;
        const auto result = QJsonDocument::fromJson(response.toUtf8()).object();
        if (result.isEmpty())
            fail(tr("Не удалось выполнить запрос PNT на Android."));
        else
            acceptResult(result);
    });
    watcher->setFuture(QtConcurrent::run([payload]() {
        const auto input = QJniObject::fromString(payload);
        return QJniObject::callStaticObjectMethod("org/amnezia/vpn/PntTransport", "request",
                                                  "(Ljava/lang/String;)Ljava/lang/String;", input.object<jstring>())
                .toString();
    }));
    emit changed();
    return;
#endif
    m_process.setProgram(QDir(QCoreApplication::applicationDirPath()).filePath("pnt-transport.exe"));
    m_process.setArguments({ "_vpn-client" });
    m_process.start();
    if (!m_process.waitForStarted(3000)) {
        fail(tr("Не удалось запустить транспорт PNT."));
        return;
    }
    m_process.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    emit changed();
}

void PntController::readOutput()
{
    m_output += m_process.readAllStandardOutput();
    while (m_output.contains('\n')) {
        const auto end = m_output.indexOf('\n');
        const auto line = m_output.left(end);
        m_output.remove(0, end + 1);
        const auto result = QJsonDocument::fromJson(line).object();
        if (!result.isEmpty())
            acceptResult(result);
    }
}

void PntController::acceptResult(const QJsonObject &result)
{
    if (result.contains("mode"))
        m_connectionMode = result.value("mode").toString();
    if (result.value("status").toString() == "statistics") {
        m_handshake = result.value("handshake").toInteger();
        emit changed();
        return;
    }
    if (result.contains("error")) {
        const auto message = result.value("error").toString();
        if (result.value("name").toString() == "audit-update") {
            if (m_action == "connect" && !m_sessionStarted)
                fail(auditUpdateMessage(message));
            return;
        }
        fail(message);
        return;
    }
    if (result.contains("status")) {
        if (result.value("status").toString() == "routing") {
            m_status = m_connection->isConnected() ? tr("Подключено через PNT")
                                                   : tr("Маршрут PNT готов, проверка VPN-соединения…");
            emit changed();
            return;
        }
        m_status = result.value("mode").toString() == "direct" ? tr("Подключено напрямую") : tr("Подключено через PNT");
        emit changed();
        return;
    }
    if (m_action == "import") {
        m_profile = m_pendingProfile;
        m_pendingProfile = { };
        m_settings->setValue("Pnt/profile", QJsonDocument(m_profile).toJson(QJsonDocument::Compact));
        if (m_settings->value("Pnt/profile").toByteArray() != QJsonDocument(m_profile).toJson(QJsonDocument::Compact)) {
            m_profile = { };
            fail(tr("Не удалось сохранить профиль в защищённом хранилище устройства."));
            return;
        }
        m_status = tr("Профиль PNT импортирован.");
        loadNotifications();
        refreshNotifications();
    } else if (m_action == "catalog") {
        const auto entrypoints = result.value("entrypoints").toArray();
        if (!entrypoints.isEmpty()) {
            auto profile = m_profile;
            profile["discoveredEntrypoints"] = entrypoints;
            const auto data = QJsonDocument(profile).toJson(QJsonDocument::Compact);
            m_settings->setValue("Pnt/profile", data);
            if (m_settings->value("Pnt/profile").toByteArray() != data) {
                fail(tr("Не удалось сохранить профиль в защищённом хранилище устройства."));
                return;
            }
            m_profile = profile;
        }
        m_catalog.clear();
        const auto nodes = result.value("nodes").toArray();
        for (const auto &item : result.value("servers").toArray()) {
            auto server = item.toObject();
            for (const auto &node : nodes) {
                if (node.toObject().value("id") == server.value("id")) {
                    server["ip"] = node.toObject().value("ip");
                    break;
                }
            }
            server["pingMs"] = -1;
            server["loadPercent"] = -1;
            m_catalog.append(server.toVariantMap());
        }
        m_catalogLoadRequest.invalidate();
        m_catalogLoadSample.invalidate();
        if (result.value("loads").isArray()) {
            m_catalogLoadRequest.start();
            m_catalogLoadSample.start();
            updateCatalogLoads(result);
        }
        m_status = m_catalog.isEmpty() ? tr("Для этого профиля нет доступных VPN-серверов.") : tr("Выберите VPN-сервер");
        emit serversReady();
        refreshCatalogPings();
    } else if (m_action == "connect" && result.contains("config")) {
        if (!result.value("splitPolicy").isUndefined() && !result.value("splitPolicy").isNull()
            && !result.value("splitPolicy").isObject()) {
            fail(tr("VPN-сервер вернул неподдерживаемые правила раздельного туннелирования."));
            return;
        }
        const auto policy = result.value("splitPolicy").toObject();
        const auto generation = m_generation;
        resolveSplitPolicy(policy, [this, generation, result, policy](const QStringList &routes, const QString &error) {
            if (generation != m_generation)
                return;
            if (!error.isEmpty()) {
                fail(error);
                return;
            }
            startSession(result, policy, routes);
        });
        return;
    }
    m_busy = false;
    emit changed();
}

void PntController::startSession(const QJsonObject &result, const QJsonObject &policy, const QStringList &routes)
{
    m_serverHost = result.value("host").toString();
    m_settings->setValue("Pnt/serverHost", m_serverHost);
    const auto match = QRegularExpression("(?m)^Address\\s*=\\s*([^\\r\\n]+)").match(result.value("config").toString());
    m_vpnAddress = match.hasMatch() ? match.captured(1).trimmed() : QString();
    m_settings->setValue("Pnt/vpnAddress", m_vpnAddress);
    auto imported = m_importer->extractConfigFromData(result.value("config").toString(), "pnt.conf");
    if (imported.config.isEmpty() || imported.errorCode != amnezia::ErrorCode::NoError) {
        fail(tr("VPN-сервер вернул неподдерживаемую конфигурацию."));
        return;
    }
    if (!m_sessionServer.isEmpty())
        m_servers->removeServer(m_sessionServer);
    auto bypass = result.value("entrypoints").toArray();
    bypass.append(result.value("host"));
    QJsonObject metadata { { "server", result.value("server") }, { "controlAddresses", bypass } };
    if (!policy.value("mode").toString().isEmpty()) {
        metadata["splitPolicy"] = policy;
        metadata["splitRoutes"] = QJsonArray::fromStringList(routes);
    }
#ifdef Q_OS_ANDROID
        metadata["profile"] = m_profile;
        metadata["deviceEpoch"] = result.value("deviceEpoch");
        metadata["splitPolicyVersion"] = 1;
        m_settings->setValue("Pnt/deviceEpoch", result.value("deviceEpoch").toString());
#endif
        imported.config["pnt"] = metadata;
        m_sessionServer = m_servers->addServer({ }, imported.config, serverConfigUtils::Native);
        m_servers->setDefaultServer(m_sessionServer);
        m_sessionStarted = true;
        m_splitPolicy = policy;
        m_splitRoutes = routes;
        const auto error = m_connection->openConnection(m_sessionServer);
        if (error != amnezia::ErrorCode::NoError) {
            fail(tr("Не удалось запустить VPN. Проверьте установку службы PNT VPN."));
            return;
        }
        m_status = tr("Проверка прямого VPN-соединения…");
    m_busy = false;
    emit changed();
}

void PntController::stopAgent()
{
    ++m_generation;
#ifdef Q_OS_ANDROID
    return;
#endif
    if (m_process.state() == QProcess::NotRunning)
        return;
    m_process.write("stop\n");
    if (!m_process.waitForFinished(2000)) {
        m_process.kill();
        m_process.waitForFinished(2000);
    }
}

void PntController::fail(const QString &message)
{
    m_status = message;
    m_busy = false;
    clearSplitPolicy();
    if (m_sessionStarted) {
        m_sessionStarted = false;
        m_connection->closeConnection();
    }
    m_process.kill();
    emit changed();
}

QString PntController::auditUpdateMessage(const QString &message) const
{
    return message.isEmpty() ? tr("PNT-сеть в режиме обновления. Дождитесь завершения и повторите попытку позже.") : message;
}
