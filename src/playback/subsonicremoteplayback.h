/*
 * Fooyin Subsonic plugin
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <memory>

namespace Fooyin {
class AudioLoader;
class NetworkAccessManager;
class SettingsManager;

namespace Subsonic {
class SessionCache;
class SubsonicBufferMonitor;

/*!
 * Makes Subsonic HTTP streams seekable/pausable.
 *
 * Fooyin's default remote device is sequential. This installs a seekable HTTP-Range device
 * through a custom RemoteSourceProvider (hiding the URL from decoders via
 * shouldExposePathToDecoder) and registers a decoder that wraps fooyin's own FFmpeg decoder,
 * handing it that device with the real track so fooyin's remote-stream handling applies.
 *
 * Devices and the next-track prefetcher share @p cache, so a track is downloaded once and a
 * prefetched next track starts without buffering. Returns the monitor that devices publish to.
 */
std::shared_ptr<SubsonicBufferMonitor> registerSubsonicRemotePlayback(
    const std::shared_ptr<AudioLoader>& loader, std::shared_ptr<NetworkAccessManager> network,
    SettingsManager* settings, std::shared_ptr<SessionCache> cache);

//! Allows a not-yet-started decoder to prime a target stream for a manual track change.
void setRemotePrepareTargetAllowed(bool allowed);
} // namespace Subsonic
} // namespace Fooyin
