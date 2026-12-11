/*
 * Fooyin Subsonic plugin
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "subsonicclient.h"

#include <core/network/networkutils.h>

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QSslError>
#include <QStringList>
#include <QTimer>

#include <algorithm>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(SUBSONIC, "fy.subsonic")

namespace {
void addQueryValue(QUrlQuery& query, const QString& key, const QString& value)
{
    // QUrlQuery accepts existing %-escapes and leaves '+' alone. These values are plain text.
    query.addQueryItem(key, QString::fromLatin1(QUrl::toPercentEncoding(value)));
}

QJsonArray asArray(const QJsonValue& value)
{
    if(value.isArray()) {
        return value.toArray();
    }
    if(value.isObject()) {
        return {value.toObject()};
    }
    return {};
}

QString randomSalt()
{
    static constexpr auto Chars = "abcdefghijklmnopqrstuvwxyz0123456789"_L1;
    QString salt;
    salt.reserve(12);
    for(int i{0}; i < 12; ++i) {
        salt.append(Chars.at(QRandomGenerator::global()->bounded(Chars.size())));
    }
    return salt;
}
} // namespace

namespace Fooyin::Subsonic {
SubsonicClient::SubsonicClient(std::shared_ptr<QNetworkAccessManager> network, SubsonicSettings settings,
                               QObject* parent)
    : QObject{parent}
    , m_network{std::move(network)}
    , m_settings{std::move(settings)}
{ }

void SubsonicClient::setSettings(const SubsonicSettings& settings)
{
    m_settings = settings;
}

void SubsonicClient::getArtists(ArrayCallback callback)
{
    get(u"getArtists"_s, {}, [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
        if(!error.isEmpty()) {
            callback({}, error);
            return;
        }

        QJsonArray artists;
        for(const QJsonValue& index : asArray(response.value(u"artists"_s).toObject().value(u"index"_s))) {
            for(const QJsonValue& artist : asArray(index.toObject().value(u"artist"_s))) {
                artists.append(artist);
            }
        }
        callback(artists, {});
    });
}

void SubsonicClient::getArtist(const QString& id, ObjectCallback callback)
{
    QUrlQuery query;
    addQueryValue(query, u"id"_s, id);
    get(u"getArtist"_s, query,
        [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
            callback(response.value(u"artist"_s).toObject(), error);
        });
}

void SubsonicClient::getAlbum(const QString& id, ObjectCallback callback)
{
    QUrlQuery query;
    addQueryValue(query, u"id"_s, id);
    get(u"getAlbum"_s, query,
        [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
            callback(response.value(u"album"_s).toObject(), error);
        });
}

void SubsonicClient::getPlaylists(ArrayCallback callback)
{
    get(u"getPlaylists"_s, {}, [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
        callback(asArray(response.value(u"playlists"_s).toObject().value(u"playlist"_s)), error);
    });
}

void SubsonicClient::getPlaylist(const QString& id, ObjectCallback callback)
{
    QUrlQuery query;
    addQueryValue(query, u"id"_s, id);
    get(u"getPlaylist"_s, query,
        [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
            callback(response.value(u"playlist"_s).toObject(), error);
        });
}

void SubsonicClient::getMusicFolders(ArrayCallback callback)
{
    get(u"getMusicFolders"_s, {},
        [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
            callback(asArray(response.value(u"musicFolders"_s).toObject().value(u"musicFolder"_s)), error);
        });
}

void SubsonicClient::ping(std::function<void(const QJsonObject& response, const QString& error)> callback)
{
    get(u"ping"_s, {}, [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
        callback(response, error);
    });
}

void SubsonicClient::scrobble(const QString& id, bool submission)
{
    if(!m_settings.isValid() || id.isEmpty()) {
        return;
    }

    QUrlQuery query;
    addQueryValue(query, u"id"_s, id);
    query.addQueryItem(u"submission"_s, submission ? u"true"_s : u"false"_s);
    if(submission) {
        query.addQueryItem(u"time"_s, QString::number(QDateTime::currentMSecsSinceEpoch()));
    }

    // Fire and forget; scrobble responses carry no data worth surfacing.
    get(u"scrobble"_s, query, [](const QJsonObject&, const QString&) {});
}

void SubsonicClient::star(const QString& id, bool star)
{
    if(!m_settings.isValid() || id.isEmpty()) {
        return;
    }
    QUrlQuery query;
    addQueryValue(query, u"id"_s, id);
    get(star ? u"star"_s : u"unstar"_s, query, [](const QJsonObject&, const QString&) {});
}

void SubsonicClient::getStarred(ArrayCallback callback)
{
    get(u"getStarred2"_s, {}, [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
        if(!error.isEmpty()) {
            callback({}, error);
            return;
        }
        callback(asArray(response.value(u"starred2"_s).toObject().value(u"song"_s)), {});
    });
}

void SubsonicClient::getAlbumList2(const QString& type, ArrayCallback callback, int size, int offset)
{
    QUrlQuery query;
    addQueryValue(query, u"type"_s, type);
    query.addQueryItem(u"size"_s, QString::number(std::max(1, size)));
    if(offset > 0) {
        query.addQueryItem(u"offset"_s, QString::number(offset));
    }
    get(u"getAlbumList2"_s, query, [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
        callback(error.isEmpty() ? asArray(response.value(u"albumList2"_s).toObject().value(u"album"_s))
                                 : QJsonArray{},
                 error);
    });
}

void SubsonicClient::getRandomSongs(ArrayCallback callback, int count)
{
    QUrlQuery query;
    query.addQueryItem(u"size"_s, QString::number(std::max(1, count)));
    get(u"getRandomSongs"_s, query, [callback = std::move(callback)](const QJsonObject& response, const QString& error) {
        callback(error.isEmpty() ? asArray(response.value(u"randomSongs"_s).toObject().value(u"song"_s)) : QJsonArray{},
                 error);
    });
}

void SubsonicClient::createPlaylist(const QString& name, const QStringList& songIds,
                                    ResultCallback callback)
{
    if(name.trimmed().isEmpty()) {
        callback(false, tr("Playlist name is empty."));
        return;
    }
    QUrlQuery query;
    addQueryValue(query, u"name"_s, name);
    for(const QString& id : songIds) {
        addQueryValue(query, u"songId"_s, id);
    }
    get(u"createPlaylist"_s, query, [callback = std::move(callback)](const QJsonObject&, const QString& error) {
        callback(error.isEmpty(), error);
    });
}

void SubsonicClient::renamePlaylist(const QString& id, const QString& name,
                                    ResultCallback callback)
{
    QUrlQuery query;
    addQueryValue(query, u"playlistId"_s, id);
    addQueryValue(query, u"name"_s, name);
    get(u"updatePlaylist"_s, query, [callback = std::move(callback)](const QJsonObject&, const QString& error) {
        callback(error.isEmpty(), error);
    });
}

void SubsonicClient::addToPlaylist(const QString& id, const QStringList& songIds,
                                   ResultCallback callback)
{
    QUrlQuery query;
    addQueryValue(query, u"playlistId"_s, id);
    for(const QString& songId : songIds) {
        addQueryValue(query, u"songIdToAdd"_s, songId);
    }
    get(u"updatePlaylist"_s, query, [callback = std::move(callback)](const QJsonObject&, const QString& error) {
        callback(error.isEmpty(), error);
    });
}

void SubsonicClient::removeFromPlaylist(const QString& id, QList<int> indexes,
                                        ResultCallback callback)
{
    if(id.isEmpty() || indexes.isEmpty()) {
        callback(false, tr("Nothing to remove."));
        return;
    }

    // Highest first: servers that remove one by one then never shift the indexes still to be removed.
    std::sort(indexes.begin(), indexes.end(), std::greater<>());

    QUrlQuery query;
    addQueryValue(query, u"playlistId"_s, id);
    for(const int index : indexes) {
        query.addQueryItem(u"songIndexToRemove"_s, QString::number(index));
    }
    get(u"updatePlaylist"_s, query, [callback = std::move(callback)](const QJsonObject&, const QString& error) {
        callback(error.isEmpty(), error);
    });
}

void SubsonicClient::deletePlaylist(const QString& id, ResultCallback callback)
{
    QUrlQuery query;
    addQueryValue(query, u"id"_s, id);
    get(u"deletePlaylist"_s, query, [callback = std::move(callback)](const QJsonObject&, const QString& error) {
        callback(error.isEmpty(), error);
    });
}

void SubsonicClient::search(const QString& query, int artistCount, int albumCount, int songCount,
                            SearchCallback callback, int songOffset)
{
    const auto makeQuery = [query, artistCount, albumCount, songCount, songOffset] {
        QUrlQuery q;
        addQueryValue(q, u"query"_s, query);
        q.addQueryItem(u"artistCount"_s, QString::number(artistCount));
        q.addQueryItem(u"albumCount"_s, QString::number(albumCount));
        q.addQueryItem(u"songCount"_s, QString::number(songCount));
        if(songOffset > 0) {
            q.addQueryItem(u"songOffset"_s, QString::number(songOffset));
        }
        return q;
    };

    // search3 is the ID3 version (OpenSubsonic/Navidrome); older servers only have search2.
    get(u"search3"_s, makeQuery(),
        [this, makeQuery, callback = std::move(callback)](const QJsonObject& response, const QString& error) mutable {
            if(error.isEmpty()) {
                callback(response.value(u"searchResult3"_s).toObject(), {});
                return;
            }

            get(u"search2"_s, makeQuery(),
                [callback = std::move(callback)](const QJsonObject& response2, const QString& error2) mutable {
                    callback(response2.value(u"searchResult2"_s).toObject(), error2);
                });
        });
}

QUrl SubsonicClient::streamUrl(const QString& id) const
{
    QUrlQuery query;
    addQueryValue(query, u"id"_s, id);

    if(m_settings.format.isEmpty() || m_settings.format == "raw"_L1) {
        // Direct play of the original file; also avoids the transcoding path entirely.
        query.addQueryItem(u"format"_s, u"raw"_s);
        query.addQueryItem(u"maxBitRate"_s, u"0"_s);
    }
    else {
        addQueryValue(query, u"format"_s, m_settings.format);
        if(m_settings.maxBitRate > 0) {
            query.addQueryItem(u"maxBitRate"_s, QString::number(m_settings.maxBitRate));
        }
        // Gives the stream cache a size estimate for a transcoded response.
        query.addQueryItem(u"estimateContentLength"_s, u"true"_s);
    }

    return buildUrl(u"stream"_s, query);
}

QNetworkReply* SubsonicClient::getCoverArt(const QString& id, int size) const
{
    QUrlQuery query;
    addQueryValue(query, u"id"_s, id);
    if(size > 0) {
        query.addQueryItem(u"size"_s, QString::number(size));
    }
    auto request = makeNetworkRequest(buildUrl(u"getCoverArt"_s, query), NetworkRequestOption::AcceptAny);
    request.setAttribute(QNetworkRequest::AutoDeleteReplyOnFinishAttribute, true);
    auto* reply = m_network->get(request);
    if(m_settings.ignoreSslErrors) {
        connect(reply, &QNetworkReply::sslErrors, reply,
                [reply](const QList<QSslError>&) { reply->ignoreSslErrors(); });
    }
    QTimer::singleShot(10000, reply, &QNetworkReply::abort);
    return reply;
}

void SubsonicClient::get(const QString& method, const QUrlQuery& query, ResponseCallback callback)
{
    if(!m_settings.isValid()) {
        callback({}, tr("Subsonic server is not configured."));
        return;
    }

    QNetworkRequest request = makeNetworkRequest(
        buildUrl(method, query), NetworkRequestOption::AlwaysNetwork | NetworkRequestOption::AcceptAny);
    request.setTransferTimeout(15000);
    QNetworkReply* reply = m_network->get(request);
    if(m_settings.ignoreSslErrors) {
        connect(reply, &QNetworkReply::sslErrors, reply,
                [reply](const QList<QSslError>&) { reply->ignoreSslErrors(); });
    }
    connect(reply, &QNetworkReply::finished, this, [reply, callback = std::move(callback), method]() {
        reply->deleteLater();

        if(reply->error() != QNetworkReply::NoError) {
            qCWarning(SUBSONIC) << "Request failed:" << method << reply->errorString();
            callback({}, reply->errorString());
            return;
        }

        QJsonParseError parseError;
        const QByteArray payload      = reply->readAll();
        const QJsonDocument document  = QJsonDocument::fromJson(payload, &parseError);
        qCDebug(SUBSONIC) << "Request ok:" << method << "response=" << payload.size() << "bytes";
        if(parseError.error != QJsonParseError::NoError || !document.isObject()) {
            callback({}, SubsonicClient::tr("Invalid response from the Subsonic server."));
            return;
        }

        const QJsonObject response = document.object().value(u"subsonic-response"_s).toObject();
        if(response.value(u"status"_s).toString() != "ok"_L1) {
            const QJsonObject error = response.value(u"error"_s).toObject();
            callback({}, error.value(u"message"_s).toString(tr("Subsonic request failed.")));
            return;
        }

        callback(response, {});
    });
}

QUrl SubsonicClient::buildUrl(const QString& method, QUrlQuery query) const
{
    QUrl url{m_settings.server.trimmed()};
    if(url.scheme().isEmpty()) {
        url = QUrl{u"http://"_s + m_settings.server.trimmed()};
    }

    QString path = url.path();
    while(path.endsWith(u'/')) {
        path.chop(1);
    }
    // Accept both "https://host" and "https://host/rest" as the configured server URL.
    if(path.endsWith(u"/rest"_s, Qt::CaseInsensitive)) {
        path.chop(5);
    }
    url.setPath(path + u"/rest/"_s + method);

    if(m_settings.authMode == u"apiKey"_s) {
        addQueryValue(query, u"apiKey"_s, m_settings.apiKey);
    }
    else if(m_settings.authMode == u"password"_s) {
        addQueryValue(query, u"u"_s, m_settings.username);
        addQueryValue(query, u"p"_s, m_settings.password);
    }
    else {
        const QString salt = randomSalt();
        addQueryValue(query, u"u"_s, m_settings.username);
        query.addQueryItem(u"s"_s, salt);
        query.addQueryItem(u"t"_s, QString::fromLatin1(QCryptographicHash::hash((m_settings.password + salt).toUtf8(),
                                                                               QCryptographicHash::Md5)
                                                          .toHex()));
    }
    query.addQueryItem(u"v"_s, u"1.16.1"_s);
    query.addQueryItem(u"c"_s, u"fooyin-subsonic"_s);
    query.addQueryItem(u"f"_s, u"json"_s);
    if(!m_settings.musicFolderId.isEmpty()) {
        addQueryValue(query, u"musicFolderId"_s, m_settings.musicFolderId);
    }
    url.setQuery(query);

    return url;
}
} // namespace Fooyin::Subsonic
