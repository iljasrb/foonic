/*
 * Fooyin Subsonic plugin
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "subsonicplaybackcontroller.h"

#include "subsonicclient.h"
#include "subsonicsettings.h"
#include "subsonicstreamcache.h"
#include "subsonicstreamutils.h"

#include <core/network/networkaccessmanager.h>
#include <core/player/playercontroller.h>
#include <core/track.h>

#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <utility>

using namespace Qt::StringLiterals;

namespace Fooyin::Subsonic {
SubsonicPlaybackController::SubsonicPlaybackController(std::shared_ptr<NetworkAccessManager> network,
                                                       SettingsManager* settings, PlayerController* player,
                                                       std::shared_ptr<SessionCache> cache, QObject* parent)
    : QObject{parent}
    , m_settings{settings}
    , m_client{new SubsonicClient{network, loadSubsonicSettings(settings), this}}
    , m_player{player}
    , m_cache{std::move(cache)}
{
    if(!m_player) {
        return;
    }

    connect(m_player, &PlayerController::currentTrackChanged, this, [this](const Track& track) {
        const QString newId = songIdForTrack(track);
        qCDebug(SUBSONIC) << "current track" << newId;

        m_currentId = newId;
        m_nextId.clear();
        updatePinnedTracks();
        startScrobble(track);
    });
    connect(m_player, &PlayerController::upcomingTrackChanged, this,
            [this](const Player::UpcomingTrack& upcoming) {
                const QUrl url{upcoming.track.track.filepath()};
                const QString nextId
                    = isSubsonicStreamUrl(url) ? QUrlQuery{url}.queryItemValue(u"id"_s) : QString{};
                qCDebug(SUBSONIC) << "upcoming track" << nextId << "previous" << m_nextId;

                if(nextId == m_nextId) {
                    return;
                }

                m_nextId = (nextId.isEmpty() || nextId == m_currentId) ? QString{} : nextId;
                updatePinnedTracks(); // unpin the previous next track
            });
    connect(m_player, &PlayerController::positionChanged, this, [this](uint64_t ms) { maybeScrobble(ms); });
}

QString SubsonicPlaybackController::songIdForTrack(const Track& track) const
{
    const QUrl url{track.filepath()};
    return isSubsonicStreamUrl(url) ? QUrlQuery{url}.queryItemValue(u"id"_s) : QString{};
}

void SubsonicPlaybackController::startScrobble(const Track& track)
{
    m_scrobbleId.clear();
    m_scrobbleAt = 0;
    m_scrobbled   = false;

    const SubsonicSettings settings = loadSubsonicSettings(m_settings);
    if(!settings.scrobblePlays) {
        return;
    }

    const QString id = songIdForTrack(track);
    if(id.isEmpty()) {
        return;
    }

    // Report the play when half the track is done, or after four minutes for long tracks.
    const uint64_t duration = track.duration();
    m_scrobbleAt = duration > 0 ? std::min<uint64_t>(duration / 2, 4ULL * 60 * 1000) : 4ULL * 60 * 1000;
    m_scrobbleId = id;

    m_client->setSettings(settings);
    m_client->scrobble(id, false); // now playing
    qCDebug(SUBSONIC) << "Now playing" << id << "scrobble at" << m_scrobbleAt << "ms";
}

void SubsonicPlaybackController::maybeScrobble(uint64_t positionMs)
{
    if(m_scrobbled || m_scrobbleId.isEmpty() || positionMs < m_scrobbleAt) {
        return;
    }

    m_scrobbled = true;
    m_client->scrobble(m_scrobbleId, true);
    qCDebug(SUBSONIC) << "Scrobbled" << m_scrobbleId;
}

void SubsonicPlaybackController::updatePinnedTracks()
{
    if(!m_cache) {
        return;
    }

    QSet<QString> pins;
    if(!m_currentId.isEmpty()) {
        pins.insert(m_currentId);
    }
    if(!m_nextId.isEmpty()) {
        pins.insert(m_nextId);
    }

    for(const QString& id : std::as_const(m_pinnedIds)) {
        if(!pins.contains(id)) {
            m_cache->unpin(id);
        }
    }
    for(const QString& id : std::as_const(pins)) {
        m_cache->pin(id);
    }
    m_pinnedIds = pins;
    m_cache->evict();
}
} // namespace Fooyin::Subsonic
