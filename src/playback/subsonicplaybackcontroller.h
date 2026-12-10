/*
 * Fooyin Subsonic plugin
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <QObject>
#include <QSet>
#include <QString>

#include <cstdint>
#include <memory>

namespace Fooyin {
class NetworkAccessManager;
class PlayerController;
class SettingsManager;
class Track;

namespace Subsonic {
class SessionCache;
class SubsonicClient;

/*!
 * Playback-side companion for remote Subsonic streams: scrobbling and pinning the current and
 * upcoming tracks in the shared session cache. Playback behaviour itself (crossfading, fading,
 * gapless preparation, buffering) is left entirely to fooyin.
 */
class SubsonicPlaybackController : public QObject
{
    Q_OBJECT

public:
    SubsonicPlaybackController(std::shared_ptr<NetworkAccessManager> network, SettingsManager* settings,
                               PlayerController* player, std::shared_ptr<SessionCache> cache,
                               QObject* parent = nullptr);

private:
    void startScrobble(const Track& track);
    void maybeScrobble(uint64_t positionMs);
    [[nodiscard]] QString songIdForTrack(const Track& track) const;

    void updatePinnedTracks();

    SettingsManager* m_settings;
    SubsonicClient* m_client;
    PlayerController* m_player;
    std::shared_ptr<SessionCache> m_cache;

    QString m_scrobbleId;
    uint64_t m_scrobbleAt{0};
    bool m_scrobbled{false};

    QString m_currentId;
    QString m_nextId;
    QSet<QString> m_pinnedIds;
};
} // namespace Subsonic
} // namespace Fooyin
