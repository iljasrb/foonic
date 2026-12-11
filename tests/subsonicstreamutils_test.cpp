/*
 * Fooyin Subsonic plugin
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Self-check for the Subsonic URL/Content-Range parsing used to make remote streams seekable.
 */

// Keep assertions active in Release builds; CI configures the tests with -DNDEBUG.
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "subsonicstreamutils.h"

#include <cassert>
#include <iostream>

using namespace Fooyin::Subsonic;

int main()
{
    assert(streamSongId(QUrl{QStringLiteral("https://music.example/rest/stream?id=42")}) == QStringLiteral("42"));
    assert(streamSongId(QUrl{QStringLiteral("http://host/sub/rest/stream?a=b&id=42&format=raw")}) == QStringLiteral("42"));
    assert(streamSongId(QUrl{QStringLiteral("https://music.example/rest/stream")}).isEmpty());
    assert(streamSongId(QUrl{QStringLiteral("https://music.example/rest/getCoverArt?id=42")}).isEmpty());
    assert(streamSongId(QUrl{QStringLiteral("file:///music/track.flac")}).isEmpty());

    const QString opaqueId = QStringLiteral("folder/track+mix&take%2F#1");
    const QUrl schemePath{streamTrackPath(opaqueId)};
    assert(streamSongId(schemePath) == opaqueId);

    const ContentRange full = parseContentRange(QByteArrayLiteral("bytes 0-999/1000"));
    assert(full.start == 0);
    assert(full.end == 999);
    assert(full.total == 1000);

    const ContentRange mid = parseContentRange(QByteArrayLiteral("bytes 500-999/1000"));
    assert(mid.start == 500);
    assert(mid.end == 999);
    assert(mid.total == 1000);

    const ContentRange unknown = parseContentRange(QByteArrayLiteral("bytes 0-99/*"));
    assert(unknown.start == 0);
    assert(unknown.end == 99);
    assert(unknown.total == -1);

    const ContentRange unsatisfiable = parseContentRange(QByteArrayLiteral("bytes */1000"));
    assert(unsatisfiable.start == -1);
    assert(unsatisfiable.end == -1);
    assert(unsatisfiable.total == 1000);

    const ContentRange malformed = parseContentRange(QByteArrayLiteral("garbage"));
    assert(malformed.start == -1);
    assert(malformed.end == -1);
    assert(malformed.total == -1);

    std::cout << "subsonicstreamutils: ok\n";
    return 0;
}
