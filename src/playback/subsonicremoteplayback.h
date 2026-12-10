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

/*!
 * Makes Subsonic HTTP streams seekable/pausable.
 *
 * Fooyin's default remote device is sequential. This installs a seekable HTTP-Range device
 * through a custom RemoteSourceProvider (hiding the URL from decoders via
 * shouldExposePathToDecoder) and registers a decoder and reader that wrap fooyin's own FFmpeg
 * backend, handing it that device with the real track so fooyin's remote-stream handling
 * applies. Scheme tracks (see streamTrackPath) get the same device created by the
 * decoder/reader themselves, since fooyin supplies no device for scheme sources.
 *
 * All devices for a track share one entry in @p cache, so a track primed by fooyin for a
 * gapless transition and the same track loaded for playback reuse the same download.
 */
void registerSubsonicRemotePlayback(const std::shared_ptr<AudioLoader>& loader,
                                    std::shared_ptr<NetworkAccessManager> network, SettingsManager* settings,
                                    std::shared_ptr<SessionCache> cache);
} // namespace Subsonic
} // namespace Fooyin
