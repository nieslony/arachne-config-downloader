#include "arachneconfigdownloaderapplication.h"
#include "settings.h"
#include "dbus_extra.h"
#include "nmconnection.h"

#include <QTemporaryFile>
#include <QFileInfo>
#include <QUrl>
#include <QHostAddress>
#include <QDateTime>
#include <QDir>
#include <QDebug>
#include <QtEndian>
#include <QJsonArray>
#include <QtDBus/QDBusInterface>
#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusReply>
#include <QtDBus/QDBusArgument>
#include <QtDBus/QDBusVariant>
#include <QtDBus/QDBusObjectPath>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSystemTrayIcon>
#include <QTimeZone>
#include <QMetaType>
#include <QTextStream>
#include <QIODevice>
#include <QtConcurrent/QtConcurrent>
#include <QSequentialIterable>

#include <curl/curl.h>
#include <unistd.h>
#include <string>

struct NmConfiguration {
    QString conName;
    QString conType;
    QString conUuid;
};

bool ArachneConfigDownloaderApplication::isNmConnectionValid(const Settings& settings)
{
    QList<NmConnection> activeCons = NmConnection::activeNmConnections();
    QList<NmConnection> allowedCons = settings.allowedNmConnections();

    for (auto &actCon: activeCons) {
        if (settings.allowDownloadAllWifi() && actCon.type() == NmConnection::TypeWireless)
            return true;
        if (settings.allowDownloadAllWired() && actCon.type() == NmConnection::TypeWired)
            return true;
        if (settings.allowDownloadFromVpn() && actCon.uuid() == settings.connectionUuid())
            return true;
        for (auto &allowed: allowedCons) {
            if (actCon.uuid() == allowed.uuid())
                return true;
        }
    }

    return false;
}

static size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t totalSize = size * nmemb;
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), totalSize);
    return totalSize;
}

void ArachneConfigDownloaderApplication::onDownloadNow()
{
    QString url = Settings::getInstance().adminServerUrl();

    auto future =  QtConcurrent::run([url]() {
        // curl_global_init(CURL_GLOBAL_DEFAULT);

        CURL* curl = curl_easy_init();
        std::string readBuffer;

        if (curl) {
            // URL setzen (QString in C-String umwandeln)
            curl_easy_setopt(curl, CURLOPT_URL, url.toUtf8().constData());

            // Callback und Zielpuffer festlegen
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);

            // SPNEGO / Kerberos aktivieren
            curl_easy_setopt(curl, CURLOPT_HTTPAUTH, (long)CURLAUTH_NEGOTIATE);

            // Wichtig: Leerer Benutzername/Passwort (":"), damit das vorhandene
            // Kerberos-Ticket aus dem Cache (kinit / Windows-Login) genutzt wird
            curl_easy_setopt(curl, CURLOPT_USERPWD, ":");

            // Anfrage ausführen (blockiert den aktuellen Thread!)
            CURLcode res = curl_easy_perform(curl);

            if (res != CURLE_OK) {
                qWarning() <<
                    "Cannot download " << url << ": " <<
                    curl_easy_strerror(res);
            }
            else {
                QString::fromStdString(readBuffer);
            }

            curl_easy_cleanup(curl);
        }

        QString config = QString::fromStdString(readBuffer);
    });
}

void addKeyValue(QDBusArgument &arg, const QString &key, const QVariant &value)
{
    arg.beginStructure();
    qInfo() << key << value.toString();
    arg << key << value.toString();
    arg.endStructure();
}

void ArachneConfigDownloaderApplication::buildDBusArgument(
        QDBusArgument &arg,
        const QByteArray&json,
        const QString &conUuid)
{
    Settings &settings = Settings::getInstance();

    QJsonParseError jsonError;
    QJsonDocument jsonDoc = QJsonDocument::fromJson(json, &jsonError);
    if (jsonDoc.isNull()) {
        QString msg = QString::fromUtf8("Cannot parse json at %1: %2\n%3")
                .arg(jsonError.offset)
                .arg(jsonError.error)
                          .arg(QString::fromUtf8(json));
       throw NMException(msg);
    }
    QJsonObject jsonObj = jsonDoc.object();
    QString connectionName = jsonObj.take(QString::fromUtf8("name")).toString();
    if (connectionName.isEmpty())
        throw NMException(QString::fromUtf8("No connection name provided"));
    QJsonValue value = jsonObj.take(QString::fromUtf8("certificates"));
    if (value.isUndefined()) {
        throw NMException(QString::fromUtf8("No connection found in json"));
    }
    QJsonObject connectionObj = value.toObject();
    QString userCert = connectionObj.take(QString::fromUtf8("userCert")).toString();
    if (userCert.isEmpty())
        throw NMException(QString::fromUtf8("No userCert privided in json"));
    QString caCert = connectionObj.take(QString::fromUtf8("caCert")).toString();
    if (caCert.isEmpty())
        throw NMException(QString::fromUtf8("No caCert provided in json"));
    QString privateKey = connectionObj.take(QString::fromUtf8("privateKey")).toString();
    if (privateKey.isEmpty())
        throw NMException(QString::fromUtf8("No privateKey provided in jsoin"));

    QJsonObject dataObj = jsonObj.take(QString::fromUtf8("data")).toObject();
    if (dataObj.isEmpty())
        throw NMException(QString::fromUtf8("No connection data provided in json"));

    QJsonObject ipv4Obj = jsonObj.take(QString::fromUtf8("ipv4")).toObject();
    if (ipv4Obj.isEmpty())
        throw NMException(QString::fromUtf8("No ipv4 provided in json"));

    QString caFileName(settings.certsFolder() + QString::fromUtf8("/arachne-ca.crt"));
    QString certFileName(settings.certsFolder() + QString::fromUtf8("/arachne-cert.crt"));
    QString keyFileName(settings.certsFolder() + QString::fromUtf8("/arachne-cert.key"));

    createFile(caFileName, caCert);
    createFile(certFileName, userCert);
    createFile(keyFileName, privateKey, true);

    ConnectionSettings c;
    QMap<QString, QVariant> conSettings = {
        {QString::fromUtf8("id"), connectionName},
        {QString::fromUtf8("type"), QString::fromUtf8("vpn")},
        {QString::fromUtf8("autoconnect"), false},
        {QString::fromUtf8("permissions"), QVariant(QList<QString>{
            QString::fromUtf8("user:") + QString(QString::fromUtf8(getlogin()))
         })
        }
    };
    if (!conUuid.isEmpty())
        conSettings.insert(QString::fromUtf8("uuid"), conUuid);
    c.insert(QString::fromUtf8("connection"), conSettings);

    StringMap data;
    data.insert(QString::fromUtf8("ca"), caFileName);
    data.insert(QString::fromUtf8("cert"), certFileName);
    data.insert(QString::fromUtf8("key"), keyFileName);
    for (const QString &key : dataObj.keys()) {
        QString value = dataObj.value(key).toVariant().toString();
        qInfo().noquote().nospace() << "Data setting " << key << "=" << value << " " << dataObj.value(key);
        data.insert(key, value);
    }
    c.insert(QString::fromUtf8("vpn"), QMap<QString,QVariant>{
                {QString::fromUtf8("service-type"), QString::fromUtf8("org.freedesktop.NetworkManager.openvpn")},
                {QString::fromUtf8("data"), QVariant::fromValue(data)}
             });

    QMap<QString, QVariant> ipv4;
    bool neverDefault = ipv4Obj.value(QString::fromUtf8("never-default")).toBool();
    ipv4.insert(QString::fromUtf8("never-default"), neverDefault);
    ipv4.insert(QString::fromUtf8("method"), QString::fromUtf8("auto"));
    QStringList dnsSearch;
    for (auto s: ipv4Obj.value(QString::fromUtf8("dns-search")).toArray()) {
        dnsSearch.append(s.toString());
    }
    ipv4.insert(QString::fromUtf8("dns-search"), dnsSearch);
    Uint32List dnsServers;
    for (auto v: ipv4Obj.value(QString::fromUtf8("dns")).toArray()) {
        QHostAddress addr(v.toString());
        quint32 ip = qFromBigEndian(addr.toIPv4Address());
        dnsServers.append(ip);
        qInfo() << "DNS: " << v.toString() << addr.toIPv4Address();
    }
    qInfo() << "DNS servers: " << dnsServers;
    QVariant dnsServersV;
    dnsServersV.setValue(dnsServers);
    ipv4.insert(QString::fromUtf8("dns"), dnsServersV);
    qInfo() << ipv4;

    c.insert(QString::fromUtf8("ipv4"), ipv4);

    arg << c;
}

void ArachneConfigDownloaderApplication::updateNetworkManagerConnection(
        const QString &conUuid,
        const QByteArray&json)
{
    qInfo() << "Adding connection";
    QDBusArgument arg;
    try {
        buildDBusArgument(arg, json, conUuid);
    }
    catch (NMException ex) {
        qWarning() << ex.msg();
        return;
    }

    try {
        QString conPath = dbus_call<QDBusObjectPath>(
                    QString::fromUtf8("org.freedesktop.NetworkManager"),
                    QString::fromUtf8("/org/freedesktop/NetworkManager/Settings"),
                    QString::fromUtf8("org.freedesktop.NetworkManager.Settings"),
                    QString::fromUtf8("GetConnectionByUuid"), QVariant(conUuid)
                    )
                .value().path();
        qDebug() << "Found connection:" << conPath;
        if (conPath.isEmpty()) {
            qDebug()
                    << "No connection found with uuid "
                    << conUuid
                    << ", creating new one";
            addNetworkManagerConnection(json);
            return;
        }

        dbus_call<void>(
                            QString::fromUtf8("org.freedesktop.NetworkManager"),
                            conPath,
                            QString::fromUtf8("org.freedesktop.NetworkManager.Settings.Connection"),
                            QString::fromUtf8("Update"), QVariant::fromValue(arg)
                            );
        qDebug() << "Connection" << conUuid << "updated";
    }
    catch (DBusException ex) {
        qWarning() << ex.msg();
        addNetworkManagerConnection(json);
    }
}

void ArachneConfigDownloaderApplication::addNetworkManagerConnection(const QByteArray&json)
{
    Settings &settings = Settings::getInstance();

    qInfo() << "Adding connection";
    QDBusArgument arg;
    try {
        buildDBusArgument(arg, json);
    }
    catch (NMException ex) {
        qWarning() << ex.msg();
        return;
    }

    try {
        QString conPath = dbus_call<QDBusObjectPath>(
                    QString::fromUtf8("org.freedesktop.NetworkManager"),
                    QString::fromUtf8("/org/freedesktop/NetworkManager/Settings"),
                    QString::fromUtf8("org.freedesktop.NetworkManager.Settings"),
                    QString::fromUtf8("AddConnection"), QVariant::fromValue(arg)
                    )
                .value().path();

        QString conUuid = dbus_call<ConnectionSettings>(
                    QString::fromUtf8("org.freedesktop.NetworkManager"),
                    conPath,
                    QString::fromUtf8("org.freedesktop.NetworkManager.Settings.Connection"),
                    QString::fromUtf8("GetSettings"), QVariant())
                .value()
                .value(QString::fromUtf8("connection"))
                .value(QString::fromUtf8("uuid"))
                .toString();
        qDebug() << "Added conenction " << conUuid;
        settings.setConnectionUuid(conUuid);
    }
    catch (DBusException ex) {
        qWarning() << ex.msg();
    }
}

void ArachneConfigDownloaderApplication::createFile(
        const QString &fileName,
        const QString &content,
        bool isPrivate
        )
{
    QString absFileName(fileName);
    if (fileName.startsWith(QString::fromUtf8("~")))
        absFileName.replace(QString::fromUtf8("~"), QDir::homePath());
    QFileInfo fi(absFileName);

    QDir dir;
    if (!dir.mkpath(fi.dir().absolutePath()))
        throw NMException(QString::fromUtf8("Cannot create folder ") + fi.dir().absolutePath());

    qDebug() << "Writing " << fileName;
    QFile f(absFileName);
    if (!f.open(QIODevice::WriteOnly | QFileDevice::Text))
        throw NMException(QString::fromUtf8("Cannot open ") + absFileName);
    QTextStream stream(&f);
    stream << content;
    f.close();

    if (isPrivate)
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
}

void ArachneConfigDownloaderApplication::enableSystemTrayExtension()
{
    qInfo() << "Activating extension";
    // dbus-send --dest=org.gnome.Shell --print-reply --session /org/gnome/Shell org.gnome.Shell.Extensions.EnableExtension string:appindicatorsupport@rgcjonas.gmail.com
    try {
        QDBusConnection con = QDBusConnection::sessionBus();
        QDBusInterface iface(
            QString::fromUtf8("org.gnome.Shell"),
            QString::fromUtf8("/org/gnome/Shell"),
            QString::fromUtf8("org.gnome.Shell.Extensions"),
            con
            );
        QDBusReply<bool> reply =
            iface.call(QString::fromUtf8("EnableExtension"), QString::fromUtf8("appindicatorsupport@rgcjonas.gmail.com"));
        qDebug() << "shell extension avtivated: " << reply.value();
    }
    catch (DBusException ex) {
        qWarning() << ex.msg();
    }
    qDebug() << "finished";
}
