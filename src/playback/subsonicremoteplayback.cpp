/*
 * Fooyin Subsonic plugin
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "subsonicremoteplayback.h"

#include "subsonicclient.h"
#include "subsonicsettings.h"
#include "subsonicstreamcache.h"
#include "subsonicstreamutils.h"
#include "subsonictrack.h"

#include <core/engine/audioinput.h>
#include <core/engine/audioloader.h>
#include <core/network/networkaccessmanager.h>
#include <core/network/networkutils.h>
#include <core/network/remoteioservice.h>
#include <core/network/remotesourceprovider.h>
#include <core/network/remotestreamdevice.h>
#include <core/track.h>

#include <QBuffer>
#include <QByteArray>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFutureWatcher>
#include <QImageReader>
#include <QIODevice>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkProxyFactory>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QPromise>
#include <QSslError>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <stop_token>
#include <utility>

using namespace Qt::StringLiterals;

namespace {
// Fooyin's default for Engine/RemoteOpenTimeoutMs; used only when the setting is unset here.
constexpr auto FooyinDefaultRemoteOpenTimeout = std::chrono::milliseconds{8000};
constexpr int MaxStreamRetries = 3;
constexpr int StreamRetryDelayMs = 500;
// A dropped link does not reset the socket, so QNAM keeps the reply "in progress" and a blocked read
// never returns, freezing pause/seek until the network comes back. Time out on inactivity instead.
constexpr int StreamIdleTimeoutMs = 5000;
// FFmpeg probes a few KB backwards after a seek to find the frame boundary. Fetch this much before a
// backward target so that probe hits the cache.
constexpr qint64 SeekBackMargin = 128LL * 1024;
// A forward seek within this distance keeps the running transfer and waits for it to reach the
// target instead of cancelling and re-requesting.
constexpr qint64 CoverWaitGap = 2LL * 1024 * 1024;
// Enough audio to cover decoder prefill and a slow connection before fetching more.
constexpr qint64 ReadAheadTargetBytes = 8LL * 1024 * 1024;
// FFmpeg can issue follow-up seeks more than a second after the first one.
constexpr qint64 SeekSettleMs = 2000;
qint64 monotonicMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Fooyin's own remote open timeout. The user's Engine/RemoteOpenTimeoutMs setting governs our
// devices exactly as it governs fooyin's built-in remote device; fall back to fooyin's default.
std::chrono::milliseconds fooyinRemoteOpenTimeout(Fooyin::SettingsManager* settings)
{
    qint64 ms = settings ? settings->value(QStringLiteral("Engine/RemoteOpenTimeoutMs")).toLongLong() : 0;
    if(ms <= 0) {
        ms = FooyinDefaultRemoteOpenTimeout.count();
    }
    return std::chrono::milliseconds{std::max<qint64>(ms, 1000)};
}

// Process-lifetime thread + manager for bulk stream transfers. Fooyin's shared manager lives
// on the GUI thread, so delivering readyRead/finished there stalls the UI on disk-cache writes
// and delays fooyin's own commit processing past its transition watchdog. Intentionally leaked:
// devices may outlive any reasonable teardown point, and process exit handles the rest.
struct StreamNetworkResources
{
    QThread thread;
    QNetworkAccessManager* manager{nullptr};
};

StreamNetworkResources& streamNetworkResources()
{
    static auto* resources = [] {
        auto* instance           = new StreamNetworkResources{};
        instance->manager        = new QNetworkAccessManager{};
        instance->manager->setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);
        instance->manager->moveToThread(&instance->thread);
        instance->thread.setObjectName(QStringLiteral("foonic-stream"));
        instance->thread.start();
        return instance;
    }();
    return *resources;
}

// Diagnostics: identifies each device instance and request in the debug log.
int nextDeviceId()
{
    static std::atomic<int> next{0};
    return ++next;
}

QString streamIdentity(QUrl url)
{
    QUrlQuery query{url};
    // The per-request salt and token do not change the stream bytes.
    query.removeAllQueryItems(u"s"_s);
    query.removeAllQueryItems(u"t"_s);
    url.setQuery(query);
    return Fooyin::Subsonic::streamCacheKey(url.toString(QUrl::FullyEncoded));
}

} // namespace

namespace Fooyin::Subsonic {
namespace {
struct StreamState
{
    QPointer<QNetworkReply> reply;
    std::shared_ptr<CacheEntry> entry;

    // Total size of the track. -1 until the server tells us (or forever for chunked streams).
    qint64 total{-1};
    // Logical read position. QIODevice::pos() is not updated for sequential devices, and the
    // device can be sequential until the headers reveal a size, so keep our own offset.
    qint64 readPos{0};
    // Range requested for the current transfer and its exclusive end (-1 = open ended).
    qint64 requestedStart{-1};
    qint64 activeLimit{-1};
    // Next file offset to write bytes from the current response to. -1 until headers arrive.
    qint64 writePos{-1};
    // File offset of the first byte of the current response.
    qint64 responseStart{-1};
    // Set by seek(): the next read starts a transfer for this position.
    qint64 pendingStart{-1};
    // Set while a decoder read is blocked on an uncached position.
    qint64 waitingPos{-1};
    bool pendingRequest{false};
    // A request has been posted to the network thread but the reply does not exist yet.
    bool requestPosted{false};
    bool rangeCapable{false};
    //! Set after a range request was answered with a full 200 body from zero.
    bool ignoresRanges{false};
    bool headersProcessed{false};
    //! True when the current response is a full 200 body from offset zero.
    bool fullResponse{false};
    //! Contents of Content-Range (or Content-Length for a full response), for estimate correction.
    qint64 responseEnd{-1};
    //! True when the last request was sent without a closing byte (to EOF).
    bool openEnded{false};
    //! True when the server's total is only an estimate (transcoded stream).
    bool estimateTotal{false};
    // Throughput of the current response, used to decide whether a seek should wait or restart.
    qint64 transferStartedMs{-1};
    qint64 transferBytes{0};
    double transferRate{0.0};
    bool streamEnded{false};
    int status{0};
    int attempts{0};
    bool fatalError{false};
    bool eofResponse{false};
    int requestSequence{0};
    bool nonBlocking{false};
    bool readWouldBlock{false};
    bool aborted{false};
    QString error;
    std::stop_token token;

    std::mutex mutex;
    // Not condition_variable_any: its stop-token waits need GLIBCXX_3.4.35, which the Flatpak
    // KDE 6.11 runtime libstdc++ lacks. readData polls the stop token with timed waits instead.
    std::condition_variable ready;

    // Last seek time (steady clock). Background hole filling stays quiet briefly around seeks so
    // FFmpeg's backward probes can hit the pre-roll instead of cancelling a fill per probe.
    qint64 lastSeekMs{-1000};

    [[nodiscard]] bool canSeek() const
    {
        // A known size is enough: ranges are used when available, otherwise a seek waits for the
        // sequential transfer to reach the target. The disk cache serves everything already read.
        return total >= 0;
    }

    [[nodiscard]] bool complete() const
    {
        return total >= 0 && entry && entry->complete();
    }

    //! True while the current response is expected to reach @p pos. Caller must hold the mutex.
    [[nodiscard]] bool willCover(qint64 pos) const
    {
        if(!reply || aborted || !error.isEmpty()) {
            return false;
        }
        if(!headersProcessed) {
            return requestedStart >= 0 && requestedStart <= pos && (activeLimit < 0 || pos < activeLimit);
        }
        if(writePos < 0 || writePos > pos) {
            return false;
        }
        return activeLimit < 0 || pos < activeLimit;
    }

    //! True when waiting for the running transfer is likely faster than restarting it for @p pos.
    [[nodiscard]] bool shouldWaitFor(qint64 pos) const
    {
        if(!willCover(pos) || writePos < 0 || writePos > pos) {
            return false;
        }

        if(ignoresRanges) {
            // Re-requesting would download from zero again; waiting is always at least as good.
            return true;
        }

        const qint64 distance = pos - writePos;
        if(transferRate <= 0.0) {
            return distance <= CoverWaitGap;
        }
        constexpr qint64 MaxWaitBytes = 64LL * 1024 * 1024;
        constexpr double MaxWaitMs     = 500.0;
        return distance <= MaxWaitBytes
            && static_cast<double>(distance) * 1000.0 / transferRate <= MaxWaitMs;
    }

    //! Derives size/range support/response offset from headers. Caller must hold the mutex.
    void updateHeaders(QNetworkReply* source)
    {
        if(headersProcessed || !source) {
            return;
        }
        headersProcessed = true;
        status           = source->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

        const QByteArray contentType = source->rawHeader("Content-Type").toLower().trimmed();
        const bool errorDocument = contentType.startsWith("text/xml") || contentType.startsWith("application/xml")
            || contentType.startsWith("application/json") || contentType.startsWith("text/html");
        if(status < 400 && errorDocument) {
            error      = QStringLiteral("The server returned an error instead of audio.");
            fatalError = true;
        }

        qint64 responseOffset = requestedStart >= 0 ? requestedStart : 0;
        bool contentRangeSeen = false;
        responseEnd           = -1;
        const QByteArray contentRange = source->rawHeader("Content-Range");
        if(!contentRange.isEmpty()) {
            const ContentRange range = parseContentRange(contentRange);
            if(range.total >= 0) {
                if(estimateTotal) {
                    if(total < 0 || range.total > total) {
                        total = range.total;
                    }
                    if(entry) {
                        entry->setEstimatedTotal(range.total);
                    }
                }
                else {
                    total = range.total;
                    if(entry) {
                        entry->setTotal(total);
                    }
                }
            }
            if(range.start >= 0) {
                responseOffset = range.start;
            }
            responseEnd      = range.end;
            contentRangeSeen = true;
            rangeCapable     = true;
        }
        if(status == 206) {
            rangeCapable = true;
        }
        if(source->rawHeader("Accept-Ranges").toLower().contains("bytes")) {
            rangeCapable = true;
        }

        if(!contentRangeSeen && status == 200) {
            // The server ignored the Range request and is sending the whole file from zero. Keep all
            // of it in the cache instead of discarding a prefix; the read will wait for its offset.
            fullResponse = true;
            if(requestedStart > 0) {
                ignoresRanges = true;
            }
            responseOffset             = 0;
            const qint64 contentLength = source->header(QNetworkRequest::ContentLengthHeader).toLongLong();
            if(contentLength > 0) {
                // A 200 body is the complete representation, so its Content-Length is exact even
                // when an earlier transcoded response carried an estimate.
                if(estimateTotal) {
                    if(total < 0 || contentLength > total) {
                        total = contentLength;
                    }
                    if(entry) {
                        entry->setEstimatedTotal(contentLength);
                    }
                }
                else {
                    total = contentLength;
                    if(entry) {
                        entry->setTotal(total);
                    }
                }
                responseEnd = contentLength - 1;
            }
            activeLimit = total;
        }
        else {
            fullResponse = false;
        }

        if(status == 416 && requestedStart > 0) {
            // A 416 for a range at/after the bytes we already have means the stream ended
            // earlier than its advertised/estimated total.
            qint64 actualTotal{-1};
            if(entry) {
                const auto ranges = entry->rangeList();
                if(!ranges.empty() && ranges.front().start == 0 && requestedStart >= ranges.back().end) {
                    actualTotal = ranges.back().end;
                }
            }
            if(actualTotal < 0 && contentRangeSeen && total >= 0) {
                actualTotal = total;
            }
            if(actualTotal >= 0) {
                total = actualTotal;
                if(entry) {
                    entry->setTotal(actualTotal);
                }
                eofResponse = true;
                streamEnded = true;
                error.clear();
                fatalError = false;
                responseStart = -1;
                writePos      = -1;
                qCDebug(SUBSONIC) << "stream range beyond EOF; using actual size" << total;
                return;
            }
        }

        if(status >= 400) {
            error      = QStringLiteral("HTTP %1").arg(status);
            fatalError = status != 408 && status != 429 && status < 500;
        }
        else if(contentRangeSeen && requestedStart >= 0 && responseOffset > requestedStart) {
            // A range that starts after the requested byte can never satisfy the read.
            error = QStringLiteral("The server returned an unexpected byte range.");
        }

        responseStart     = responseOffset;
        writePos          = responseOffset;
        transferStartedMs = monotonicMs();
        transferBytes     = 0;
        qCDebug(SUBSONIC) << "stream headers: status" << status << "content-range" << contentRange << "total" << total
                          << "rangeCapable" << rangeCapable << "start" << writePos << "limit" << activeLimit;
    }

    //! Drains whatever the reply has buffered into the disk cache. Caller must hold the mutex.
    void appendFromReply(QNetworkReply* source)
    {
        if(!source || source != reply || writePos < 0 || !entry || !error.isEmpty()) {
            return;
        }

        QByteArray chunk = source->readAll();
        if(chunk.isEmpty()) {
            return;
        }

        const qint64 written = entry->writeAt(writePos, chunk.constData(), chunk.size());
        if(written <= 0) {
            error = entry->errorString();
            if(error.isEmpty()) {
                error = QStringLiteral("Could not write the stream cache.");
            }
            return;
        }

        writePos += written;
        transferBytes += written;
        if(transferStartedMs >= 0) {
            const qint64 elapsed = monotonicMs() - transferStartedMs;
            if(elapsed >= 250) {
                const double sample = static_cast<double>(transferBytes) * 1000.0 / static_cast<double>(elapsed);
                transferRate = transferRate > 0.0 ? transferRate * 0.7 + sample * 0.3 : sample;
            }
        }
        if(total > 0 && writePos > total) {
            // Estimated Content-Length (transcoding) can be wrong in both directions. Keep the
            // extra bytes and use the real high-water mark as the size instead of truncating.
            total       = writePos;
            activeLimit = total;
            entry->setTotal(total);
        }
        attempts = 0; // data is flowing again, so the next drop gets a fresh retry budget
    }
};

class SubsonicStreamDevice : public QIODevice, public RemoteStreamDevice
{
public:
    SubsonicStreamDevice(std::shared_ptr<QNetworkAccessManager> network, QUrl url, bool ignoreSslErrors,
                         std::shared_ptr<CacheEntry> entry, std::chrono::milliseconds openTimeout,
                         QObject* parent = nullptr)
        : QIODevice{parent}
        , m_network{std::move(network)}
        , m_url{std::move(url)}
        , m_estimateTotal{QUrlQuery{m_url}.queryItemValue(u"estimateContentLength"_s) == u"true"_s}
        , m_ignoreSslErrors{ignoreSslErrors}
        , m_state{std::make_shared<StreamState>()}
        , m_openTimeout{openTimeout}
    {
        m_state->entry = std::move(entry);
    }

    ~SubsonicStreamDevice() override
    {
        SubsonicStreamDevice::close();
    }

    [[nodiscard]] int id() const
    {
        return m_id;
    }

    [[nodiscard]] bool isSequential() const override
    {
        const std::scoped_lock lock{m_state->mutex};
        return !m_state->canSeek();
    }

    // The URL must never be re-opened by a decoder: all reads go through this device.
    [[nodiscard]] bool shouldExposePathToDecoder() const override
    {
        return false;
    }

    [[nodiscard]] qint64 size() const override
    {
        const std::scoped_lock lock{m_state->mutex};
        return m_state->total;
    }

    [[nodiscard]] qint64 bytesAvailable() const override
    {
        const std::scoped_lock lock{m_state->mutex};
        return m_state->entry ? m_state->entry->contiguousBytes(m_state->readPos) : 0;
    }

    [[nodiscard]] bool readWouldBlock() const override
    {
        const std::scoped_lock lock{m_state->mutex};
        return m_state->nonBlocking && m_state->readWouldBlock;
    }

    [[nodiscard]] qsizetype bufferedByteCount() const override
    {
        const std::scoped_lock lock{m_state->mutex};
        return m_state->entry ? static_cast<qsizetype>(m_state->entry->contiguousBytes(m_state->readPos)) : 0;
    }

    void setNonBlockingReadsEnabled(bool enabled) override
    {
        {
            const std::scoped_lock lock{m_state->mutex};
            m_state->nonBlocking = enabled;
            if(!enabled) {
                m_state->readWouldBlock = false;
            }
        }
        m_state->ready.notify_all();
    }

    void setReadCancellationToken(std::stop_token token) override
    {
        {
            const std::scoped_lock lock{m_state->mutex};
            m_state->token = token;
        }
        m_state->ready.notify_all();
    }

    //! Resumes the transfer from @p from after a dropped connection. Called on the decoder thread.
    void scheduleRetry(qint64 from)
    {
        const auto network = m_network;
        const QPointer<SubsonicStreamDevice> device{this};
        QMetaObject::invokeMethod(network.get(), [network, device, from] {
            QTimer::singleShot(StreamRetryDelayMs, network.get(), [device, from] {
                if(device) {
                    device->startTransfer(from, -1, true);
                }
            });
        });
    }

    //! Fills the first hole left behind by a seek so the whole track ends up cached. Network thread.
    //! Stay quiet briefly after any seek: FFmpeg usually issues several seeks before settling, and
    //! starting a hole fill in between only causes requests to be cancelled and restarted.
    void fillNextGap()
    {
        qint64 start{-1};
        qint64 end{-1};
        {
            const std::scoped_lock lock{m_state->mutex};
            if(m_state->aborted || m_state->reply || m_state->requestPosted || m_state->pendingRequest
               || !m_state->error.isEmpty() || m_state->total < 0 || m_state->waitingPos >= 0
               || monotonicMs() - m_state->lastSeekMs < SeekSettleMs) {
                return;
            }
            if(m_state->entry && m_state->entry->contiguousBytes(m_state->readPos) >= ReadAheadTargetBytes) {
                return;
            }
            auto gap = m_state->entry ? m_state->entry->firstGapFrom(m_state->readPos) : std::nullopt;
            if(!gap && m_state->entry) {
                gap = m_state->entry->firstGap(); // nothing ahead: slowly fill what is behind
            }
            if(!gap) {
                m_state->streamEnded = true;
                return;
            }
            start = gap->start;
            end   = gap->end;
        }
        startTransfer(start, end, false);
    }

    bool open(OpenMode mode) override
    {
        if(isOpen()) {
            return true;
        }
        if(!m_network || !m_url.isValid() || !(mode & ReadOnly)) {
            setErrorString(QStringLiteral("Invalid Subsonic stream."));
            return false;
        }

        bool complete{false};
        {
            const std::scoped_lock lock{m_state->mutex};
            if(!m_state->entry) {
                setErrorString(QStringLiteral("No stream cache entry for this track."));
                return false;
            }

            complete                    = m_state->entry->complete();
            m_state->total              = m_state->entry->total();
            m_state->readPos            = 0;
            m_state->requestedStart     = -1;
            m_state->activeLimit        = -1;
            m_state->writePos           = -1;
            m_state->responseStart      = -1;
            m_state->responseEnd        = -1;
            m_state->openEnded          = false;
            m_state->pendingStart       = -1;
            m_state->pendingRequest     = false;
            m_state->requestPosted      = false;
            m_state->rangeCapable       = false;
            m_state->ignoresRanges      = false;
            m_state->headersProcessed   = false;
            m_state->fullResponse       = false;
            m_state->streamEnded        = false;
            m_state->status             = 0;
            m_state->attempts           = 0;
            m_state->fatalError         = false;
            m_state->eofResponse        = false;
            m_state->estimateTotal      = m_estimateTotal;
            m_state->aborted            = false;
            m_state->error.clear();
            m_state->reply.clear();
        }

        m_clock.start();
        qCDebug(SUBSONIC) << "stream" << m_id << "open cache" << m_state->entry->path() << "total"
                          << m_state->entry->total() << "complete" << complete;
        if(!complete) {
            // Fooyin priming may already have left plenty of audio on disk. Do not start another
            // transfer until the reader gets close to the cached end.
            const qint64 cachedAhead = m_state->entry->contiguousBytes(0);
            if(cachedAhead < ReadAheadTargetBytes) {
                startTransfer(0, -1, false);
            }
        }

        // Never block the thread that owns the network manager: its event loop is what delivers the
        // reply. Fooyin opens remote sources from the GUI thread for resolver probes; waiting here
        // deadlocks the whole application and also blocks the playback stream's network callbacks.
        if(QThread::currentThread() == m_network->thread()) {
            if(!QIODevice::open(mode)) {
                setErrorString(QStringLiteral("Could not open the Subsonic stream."));
                close();
                return false;
            }
            qCDebug(SUBSONIC) << "stream" << m_id << "open deferred on the network thread";
            return true;
        }

        // Wait briefly for headers so size()/canSeek() are valid during decoder init. An entry
        // that already knows its size does not wait for the network.
        QString error;
        qint64 total{-1};
        int status{0};
        bool seekable{false};
        bool aborted{false};
        {
            std::unique_lock lock{m_state->mutex};
            if(!complete && m_state->total < 0) {
                m_state->ready.wait_for(lock, m_openTimeout, [this] {
                    return m_state->headersProcessed || m_state->streamEnded || !m_state->error.isEmpty();
                });
            }
            error    = m_state->error;
            total    = m_state->total;
            status   = m_state->status;
            seekable = m_state->canSeek();
            aborted  = m_state->aborted;
        }

        if(aborted) {
            close();
            return false;
        }
        // If the cache already told us the size, we opened without waiting for headers. A missing
        // status here only means the transfer has not answered yet, not that the server failed.
        if(!complete && total < 0 && error.isEmpty() && status < 200) {
            error = QStringLiteral("No response from the server.");
        }
        qCDebug(SUBSONIC) << "stream" << m_id << "open result: total" << total << "status" << status << "seekable"
                          << seekable << "error" << error;
        if(!error.isEmpty()) {
            setErrorString(error);
            close();
            return false;
        }
        // Open after the headers so QIODevice sees the correct sequential/seekable mode.
        if(!QIODevice::open(mode)) {
            setErrorString(QStringLiteral("Could not open the Subsonic stream."));
            close();
            return false;
        }
        return true;
    }

    void close() override
    {
        if(!m_state->aborted) {
            qCDebug(SUBSONIC) << "stream" << m_id << "close t" << m_clock.elapsed() << "requests"
                              << m_requests.load();
        }

        QPointer<QNetworkReply> reply;
        {
            const std::scoped_lock lock{m_state->mutex};
            if(m_state->aborted && !m_state->reply) {
                QIODevice::close();
                return;
            }
            m_state->aborted     = true;
            m_state->streamEnded = true;
            ++m_state->requestSequence;
            m_state->requestPosted  = false;
            m_state->pendingRequest = false;
            reply                   = m_state->reply;
            m_state->reply.clear();
        }
        m_state->ready.notify_all();

        if(reply) {
            QMetaObject::invokeMethod(m_network.get(), [reply] {
                if(reply) {
                    reply->abort();
                    reply->deleteLater();
                }
            });
        }
        QIODevice::close();
    }

    bool seek(qint64 pos) override
    {
        if(pos < 0 || !isOpen()) {
            return false;
        }

        QPointer<QNetworkReply> oldReply;
        bool refetch{false};
        {
            const std::scoped_lock lock{m_state->mutex};
            if(m_state->aborted) {
                return false;
            }
            m_state->lastSeekMs = monotonicMs();
            if(m_state->total >= 0 && pos > m_state->total) {
                return false;
            }
            if(m_state->total < 0) {
                // Unknown length: Qt treats this as a sequential device, so a real seek is not
                // possible. Reading already follows our own offset.
                return false;
            }
            // Already at the requested logical position: keep the running transfer. QIODevice's own
            // position is still synced below because its read-ahead buffer may have moved it.
            if(pos == m_state->readPos) { }
            // Already on disk: just move. A background transfer may keep running.
            else if((m_state->entry && m_state->entry->contains(pos)) || pos == m_state->total) {
                m_state->pendingRequest = false; // discard a seek that never got read
                m_state->readPos        = pos;
            }
            // The running request is about to reach the target: let the read wait for it.
            else if(m_state->shouldWaitFor(pos)) {
                m_state->readPos = pos;
            }
            else {
                // Data is elsewhere in the file: stop the old transfer and fetch the target on the
                // next read. FFmpeg often issues several seeks before reading; only the last one
                // costs a request.
                refetch                 = true;
                oldReply                = m_state->reply;
                m_state->reply.clear();
                ++m_state->requestSequence;
                m_state->requestPosted    = false;
                m_state->pendingRequest   = true;
                m_state->pendingStart     = pos;
                m_state->requestedStart   = pos;
                m_state->activeLimit      = -1;
                m_state->headersProcessed = false;
                m_state->writePos         = -1;
                m_state->responseStart    = -1;
                m_state->attempts         = 0;
                m_state->streamEnded      = false;
                m_state->error.clear();
                m_state->readPos          = pos;
            }
        }
        m_state->ready.notify_all();

        if(oldReply) {
            QMetaObject::invokeMethod(m_network.get(), [oldReply] {
                if(oldReply) {
                    oldReply->abort();
                    oldReply->deleteLater();
                }
            });
        }

        if(refetch) {
            qCDebug(SUBSONIC) << "stream" << m_id << "seek" << pos << "will fetch on next read" << "t"
                              << m_clock.elapsed();
        }
        // QIODevice::seek() asks isSequential(), which takes the same state lock, so call it only
        // after releasing ours.
        QIODevice::seek(pos);
        return true;
    }

protected:
    qint64 readData(char* data, qint64 maxSize) override
    {
        if(maxSize <= 0) {
            return 0;
        }
        const bool networkThread = QThread::currentThread() == m_network->thread();
        std::unique_lock lock{m_state->mutex};
        if(m_state->aborted) {
            return -1;
        }

        if(m_state->pendingRequest) {
            // Use the same pre-roll as a normal read. FFmpeg probes backwards for the frame
            // boundary after a seek; without this margin every probe became a new HTTP request and
            // cancelled the previous one.
            const qint64 target = m_state->pendingStart;
            m_state->pendingRequest = false;
            const qint64 from = planReadStart(target);
            const qint64 to   = planReadEnd(from);
            lock.unlock();
            startTransfer(from, to, false);
            lock.lock();
        }

        QElapsedTimer stall;
        stall.start();
        m_state->readWouldBlock = false;

        while(true) {
            if(m_state->aborted) {
                return -1;
            }

            const qint64 pos      = m_state->readPos;
            const qint64 rangeEnd = m_state->entry ? m_state->entry->rangeEnd(pos) : -1;
            if(rangeEnd > pos) {
                const qint64 count = std::min<qint64>(maxSize, rangeEnd - pos);
                const qint64 read  = m_state->entry ? m_state->entry->readAt(data, count, pos) : -1;
                if(read <= 0) {
                    const QString error = m_state->entry ? m_state->entry->errorString()
                                                         : QStringLiteral("The stream cache is unavailable.");
                    lock.unlock();
                    setErrorString(QStringLiteral("Could not read the stream cache: %1").arg(error));
                    return -1;
                }
                m_state->readWouldBlock = false;
                m_state->readPos += read;
                logReadRate(read);
                lock.unlock();
                // Keep filling holes behind/ahead while the decoder is reading cached data. Without
                // this, a hole left by a seek would only be retried when another transfer ends.
                fillNextGap();
                return read;
            }

            if(m_state->total >= 0 && pos >= m_state->total) {
                return 0;
            }
            if(!m_state->error.isEmpty()) {
                const QString error = m_state->error;
                lock.unlock();
                setErrorString(error);
                return -1;
            }
            if(m_state->streamEnded) {
                if(m_state->total < 0 || pos >= m_state->writePos) {
                    return 0;
                }
                const QString error = QStringLiteral("Stream ended before the requested position.");
                lock.unlock();
                setErrorString(error);
                return -1;
            }
            if(networkThread) {
                // Never block the thread that delivers the network callbacks. Cached bytes above
                // are still readable, so probes of a fully cached track work.
                m_state->readWouldBlock = true;
                return -1;
            }

            bool start{false};
            if(!m_state->reply && !m_state->requestPosted) {
                start = true;
            }
            else if(m_state->reply && m_state->headersProcessed && !m_state->willCover(pos)) {
                // A transfer for another part of the file is running. Abandon it and fetch this
                // position; everything already written stays cached.
                start = true;
            }

            if(start) {
                const qint64 from = planReadStart(pos);
                const qint64 to   = planReadEnd(from);
                lock.unlock();
                startTransfer(from, to, false);
                lock.lock();
                continue;
            }

            const auto readable = [this, pos] {
                return m_state->pendingRequest || (m_state->entry && m_state->entry->contains(pos))
                    || (m_state->total >= 0 && pos >= m_state->total) || !m_state->error.isEmpty()
                    || m_state->aborted || m_state->streamEnded;
            };

            m_state->waitingPos = pos;
            if(m_state->nonBlocking) {
                const bool readableNow = m_state->ready.wait_for(lock, std::chrono::milliseconds{50}, [&] {
                    return readable() || m_state->token.stop_requested();
                });
                m_state->waitingPos = -1;
                if(m_state->token.stop_requested()) {
                    return -1;
                }
                if(!readableNow) {
                    m_state->readWouldBlock = true;
                    const qint64 now        = m_clock.elapsed();
                    if(now - m_lastWouldBlockLog >= 1000) {
                        m_lastWouldBlockLog = now;
                        qCDebug(SUBSONIC) << "stream" << m_id << "read would-block at" << pos << "cached"
                                          << (m_state->entry ? m_state->entry->contiguousBytes(pos) : 0) << "t" << now;
                    }
                    return -1;
                }
            }
            else {
                // Timed wait so a stop request is noticed within 50ms; the outer loop then
                // re-evaluates whether data became readable in the meantime.
                m_state->ready.wait_for(lock, std::chrono::milliseconds{50}, [&] {
                    return readable() || m_state->token.stop_requested();
                });
                m_state->waitingPos = -1;
                if(m_state->token.stop_requested()) {
                    qCDebug(SUBSONIC) << "stream" << m_id << "read aborted by stop token at" << pos;
                    return -1;
                }
            }

            if(stall.elapsed() >= 200) {
                qCDebug(SUBSONIC) << "stream" << m_id << "read stalled" << stall.elapsed() << "ms at" << pos
                                  << "cached" << (m_state->entry ? m_state->entry->contiguousBytes(pos) : 0) << "t"
                                  << m_clock.elapsed();
                stall.restart();
            }
        }
    }

    qint64 writeData(const char* /*data*/, qint64 /*maxSize*/) override
    {
        return -1;
    }

private:
    //! Start of the range to fetch for a read at @p pos. Caller must hold the mutex.
    [[nodiscard]] qint64 planReadStart(qint64 pos) const
    {
        qint64 start = pos > SeekBackMargin ? pos - SeekBackMargin : 0;
        const qint64 cachedEnd = m_state->entry ? m_state->entry->rangeEnd(start) : -1;
        if(cachedEnd > start) {
            start = cachedEnd;
        }
        return std::min(start, pos);
    }

    //! Exclusive end of the range to fetch for a read starting at @p start, bounded by cached data.
    [[nodiscard]] qint64 planReadEnd(qint64 start) const
    {
        qint64 end = m_state->total;
        if(m_state->entry) {
            for(const ByteRange& range : m_state->entry->rangeList()) {
                if(range.start > start) {
                    if(end < 0 || range.start < end) {
                        end = range.start;
                    }
                    break;
                }
            }
        }
        if(end >= 0 && end <= start) {
            end = m_state->total;
        }
        return end;
    }

    //! One line per second while streaming: shows whether decoding continues (e.g. while paused).
    void logReadRate(qint64 count)
    {
        m_bytesRead += count;
        const qint64 now = m_clock.elapsed();
        if(now - m_lastRateLog < 1000) {
            return;
        }
        qCDebug(SUBSONIC) << "stream" << m_id << "read rate" << m_bytesRead << "B/s at" << m_state->readPos
                          << "cached"
                          << (m_state->entry ? m_state->entry->contiguousBytes(m_state->readPos) : 0) << "t" << now;
        m_bytesRead   = 0;
        m_lastRateLog = now;
    }

    //! Starts a ranged transfer. @p end is exclusive; -1 means to the end of the file.
    void startTransfer(qint64 start, qint64 end, bool retry)
    {
        const auto state = m_state;
        QPointer<QNetworkReply> oldReply;
        int sequence{0};
        bool includeEnd{false};
        {
            const std::scoped_lock lock{m_state->mutex};
            if(m_state->aborted || !m_state->entry) {
                return;
            }
            if(start < 0) {
                start = 0;
            }

            // Never re-download a cached prefix.
            const qint64 cachedEnd = m_state->entry->rangeEnd(start);
            if(cachedEnd > start) {
                start = cachedEnd;
            }
            if(m_state->total >= 0 && start >= m_state->total) {
                m_state->streamEnded = true;
                return;
            }

            if(end < 0 || (m_state->total >= 0 && end > m_state->total)) {
                end = m_state->total;
            }
            if(end >= 0 && end <= start) {
                end = m_state->total;
            }
            if(end < 0) {
                // Unknown total: bound the transfer at the next cached range so we never fetch the
                // same tail twice after a seek.
                for(const ByteRange& range : m_state->entry->rangeList()) {
                    if(range.start > start) {
                        end = range.start;
                        break;
                    }
                }
            }

            m_state->requestedStart   = start;
            m_state->activeLimit      = end;
            m_state->openEnded        = end < 0 || (m_state->total >= 0 && end == m_state->total);
            includeEnd                = !m_state->openEnded;
            m_state->responseEnd      = -1;
            m_state->headersProcessed = false;
            m_state->fullResponse     = false;
            m_state->status           = 0;
            m_state->fatalError       = false;
            m_state->eofResponse      = false;
            m_state->writePos         = -1;
            m_state->responseStart    = -1;
            m_state->streamEnded      = false;
            m_state->pendingRequest   = false;
            m_state->requestPosted    = true;
            sequence                  = ++m_state->requestSequence;
            oldReply                  = m_state->reply;
            m_state->reply.clear();
            if(!retry) {
                m_state->attempts = 0;
            }
            m_state->error.clear();
        }

        if(oldReply) {
            QMetaObject::invokeMethod(m_network.get(), [oldReply] {
                if(oldReply) {
                    oldReply->abort();
                    oldReply->deleteLater();
                }
            });
        }

        const QUrl url               = m_url;
        const bool ignoreSsl         = m_ignoreSslErrors;
        const auto network           = m_network;
        const QPointer<SubsonicStreamDevice> device{this};
        const int id                 = m_id;
        const int requestNo          = m_requests.fetch_add(1) + 1;
        const qint64 openedAt        = m_clock.elapsed();
        qCDebug(SUBSONIC) << "stream" << id << "request" << requestNo << "range" << start << '-' << end << "t"
                          << openedAt;

        QMetaObject::invokeMethod(network.get(), [network, url, ignoreSsl, state, start, end, includeEnd, sequence,
                                                  device, id, requestNo, openedAt] {
            {
                const std::scoped_lock lock{state->mutex};
                if(state->aborted || state->requestSequence != sequence) {
                    return;
                }
            }

            QNetworkRequest request = makeNetworkRequest(
                url, NetworkRequestOption::AlwaysNetwork | NetworkRequestOption::AcceptAny);
            request.setTransferTimeout(StreamIdleTimeoutMs);
            request.setRawHeader("Accept-Encoding", "identity");
            request.setPriority(QNetworkRequest::HighPriority);
            QByteArray range = QByteArrayLiteral("bytes=") + QByteArray::number(start) + '-';
            if(includeEnd && end >= 0) {
                range += QByteArray::number(end - 1);
            }
            request.setRawHeader("Range", range);

            QNetworkReply* reply = network->get(request);
            // Bound QNAM's memory: 0 means unlimited, so keep a small window and let the cache do
            // the buffering.
            reply->setReadBufferSize(1024 * 1024);

            if(ignoreSsl) {
                QObject::connect(reply, &QNetworkReply::sslErrors, reply,
                                 [reply](const QList<QSslError>&) { reply->ignoreSslErrors(); });
            }

            QObject::connect(reply, &QIODevice::readyRead, reply, [device, state, reply] {
                {
                    const std::scoped_lock lock{state->mutex};
                    if(reply == state->reply && !state->aborted) {
                        state->updateHeaders(reply);
                        state->appendFromReply(reply);
                    }
                }
                state->ready.notify_all();
            });

            QObject::connect(reply, &QNetworkReply::metaDataChanged, reply, [state, reply] {
                {
                    const std::scoped_lock lock{state->mutex};
                    if(reply == state->reply && !state->aborted) {
                        state->updateHeaders(reply);
                    }
                }
                state->ready.notify_all();
            });

            QObject::connect(reply, &QNetworkReply::finished, reply, [device, state, reply, id, requestNo] {
                qint64 retryFrom{-1};
                bool fillNext{false};
                {
                    const std::scoped_lock lock{state->mutex};
                    if(reply == state->reply) {
                        state->updateHeaders(reply);
                        state->appendFromReply(reply);
                        state->reply.clear();
                        state->requestPosted = false;

                        if(!state->aborted) {
                            const bool httpError = state->status >= 400;
                            const bool hasError = !state->eofResponse
                                && (httpError || reply->error() != QNetworkReply::NoError || !state->error.isEmpty());

                            if(hasError && !state->fatalError && state->attempts < MaxStreamRetries) {
                                ++state->attempts;
                                retryFrom = state->writePos >= 0 ? state->writePos : state->requestedStart;
                                qCDebug(SUBSONIC) << "stream" << id << "request" << requestNo << "failed:"
                                                  << reply->errorString() << "retry" << state->attempts << "from"
                                                  << retryFrom;
                                state->error.clear(); // the retry replaces the failed transfer
                                state->headersProcessed = false;
                                state->writePos         = -1;
                            }
                            else if(hasError) {
                                if(state->error.isEmpty()) {
                                    state->error = reply->errorString();
                                }
                                qCDebug(SUBSONIC) << "stream" << id << "request" << requestNo << "gave up:"
                                                  << state->error;
                            }
                            else if(state->total >= 0) {
                                if(state->estimateTotal && state->openEnded
                                   && state->writePos > state->responseStart) {
                                    // estimateContentLength is only a guess. A successful response
                                    // that ran to EOF tells us the real high-water mark.
                                    state->total = state->writePos;
                                    if(state->entry) {
                                        state->entry->setTotal(state->total);
                                    }
                                }
                                if(state->complete()) {
                                    state->streamEnded = true;
                                }
                                else if(!state->eofResponse && state->writePos <= state->responseStart) {
                                    // A finished response that delivered no bytes would otherwise make
                                    // the hole filler request the same range forever.
                                    state->error = QStringLiteral("The server sent an empty stream range.");
                                }
                                else {
                                    fillNext = true;
                                }
                            }
                            else {
                                // Chunked/transcoded response: EOF is the end of the stream. A full
                                // 200 from zero gives us the real size; a ranged response with an
                                // unknown total stays sequential.
                                if(state->fullResponse && state->responseStart == 0 && state->writePos > 0
                                   && state->entry) {
                                    state->total = state->writePos;
                                    state->entry->setTotal(state->total);
                                }
                                state->streamEnded = true;
                            }
                        }
                    }
                }
                state->ready.notify_all();
                reply->deleteLater();

                if(retryFrom >= 0 && device) {
                    device->scheduleRetry(retryFrom);
                }
                else if(fillNext && device) {
                    device->fillNextGap();
                }
            });

            QObject::connect(reply, &QNetworkReply::errorOccurred, reply,
                             [state, reply, id, requestNo](QNetworkReply::NetworkError error) {
                                 // Only logged: latching here would race the retry path in finished().
                                 qCDebug(SUBSONIC) << "stream" << id << "request" << requestNo << "error"
                                                   << static_cast<int>(error) << reply->errorString();
                                 state->ready.notify_all();
                             });

            bool superseded{false};
            {
                const std::scoped_lock lock{state->mutex};
                superseded = state->aborted || state->requestSequence != sequence;
                if(!superseded) {
                    state->reply = reply;
                    state->requestPosted = false;
                }
            }
            if(superseded) {
                // Outside the lock: abort() emits finished() synchronously on this thread, and
                // the finished handler locks the same mutex.
                reply->abort();
                reply->deleteLater();
                return;
            }
            state->ready.notify_all();
        });
    }

    std::shared_ptr<QNetworkAccessManager> m_network;
    QUrl m_url;
    bool m_estimateTotal{false};
    bool m_ignoreSslErrors;
    std::shared_ptr<StreamState> m_state;
    std::chrono::milliseconds m_openTimeout;
    int m_id{nextDeviceId()};
    std::atomic<int> m_requests{0}; // touched from both the decoder and the network thread
    QElapsedTimer m_clock;
    qint64 m_bytesRead{0};
    qint64 m_lastRateLog{-1000};
    qint64 m_lastWouldBlockLog{-1000};
};

class SubsonicRemoteSourceProvider : public RemoteSourceProvider
{
public:
    SubsonicRemoteSourceProvider(std::shared_ptr<QNetworkAccessManager> network,
                                 std::shared_ptr<RemoteIoService> fallback, SettingsManager* settings,
                                 std::shared_ptr<SessionCache> cache)
        : m_network{std::move(network)}
        , m_fallback{std::move(fallback)}
        , m_settings{settings}
        , m_cache{std::move(cache)}
    { }

    [[nodiscard]] RemoteStreamSource createStreamSource(const QUrl& url) const override
    {
        const QString songId = streamSongId(url);
        if(songId.isEmpty() || !m_network || !m_cache) {
            return m_fallback->createStreamSource(url);
        }

        auto cacheEntry = m_cache->entry(songId, streamIdentity(url));
        if(!cacheEntry) {
            return m_fallback->createStreamSource(url);
        }

        const auto ignoreSsl
            = m_settings && m_settings->value(QStringLiteral("Subsonic/IgnoreSslErrors")).toBool();
        const auto openTimeout = fooyinRemoteOpenTimeout(m_settings);

        RemoteStreamSource source;
        auto device = std::make_unique<SubsonicStreamDevice>(m_network, url, ignoreSsl,
                                                             std::move(cacheEntry), openTimeout);
        source.remoteDevice = device.get();
        source.device       = std::move(device);
        source.openTimeout  = openTimeout;
        return source;
    }

private:
    std::shared_ptr<QNetworkAccessManager> m_network;
    std::shared_ptr<RemoteIoService> m_fallback;
    SettingsManager* m_settings;
    std::shared_ptr<SessionCache> m_cache;
};

// Builds (and opens) the cache device for a foonic:// track from its song id, converting to
// the real http stream URL with current settings. Used by the decoder and reader scheme paths.
std::unique_ptr<SubsonicStreamDevice> makeSchemeDevice(SettingsManager* settings,
                                                       const std::shared_ptr<QNetworkAccessManager>& streamNetwork,
                                                       const std::shared_ptr<SessionCache>& cache,
                                                       const QString& songId, QUrl& httpUrl)
{
    if(!settings || !streamNetwork || !cache) {
        return nullptr;
    }

    const auto subsonicSettings = loadSubsonicSettings(settings);
    if(!subsonicSettings.isValid()) {
        return nullptr;
    }
    // Temporary client used purely for stream URL construction (no network IO).
    SubsonicClient client{streamNetwork, subsonicSettings};
    httpUrl = client.streamUrl(songId);

    auto entry = cache->entry(songId, streamIdentity(httpUrl));
    if(!entry) {
        return nullptr;
    }

    auto device = std::make_unique<SubsonicStreamDevice>(streamNetwork, httpUrl,
                                                         subsonicSettings.ignoreSslErrors, std::move(entry),
                                                         fooyinRemoteOpenTimeout(settings));
    if(!device->open(QIODevice::ReadOnly)) {
        qCWarning(SUBSONIC) << "could not open scheme stream:" << device->errorString();
        return nullptr;
    }
    return device;
}

class SubsonicDecoder : public AudioDecoder
{
public:
    SubsonicDecoder(DecoderCreator innerCreator, SettingsManager* settings,
                    std::shared_ptr<QNetworkAccessManager> streamNetwork, std::shared_ptr<SessionCache> cache)
        : m_innerCreator{std::move(innerCreator)}
        , m_settings{settings}
        , m_streamNetwork{std::move(streamNetwork)}
        , m_cache{std::move(cache)}
    { }

    [[nodiscard]] QStringList extensions() const override
    {
        return {};
    }

    [[nodiscard]] QStringList supportedSchemes() const override
    {
        return {u"foonic"_s};
    }

    [[nodiscard]] bool supportsRemoteSources() const override
    {
        return true;
    }

    [[nodiscard]] bool isSeekable() const override
    {
        return m_seekable;
    }

    std::optional<AudioFormat> init(const AudioSource& source, const Track& track, DecoderOptions options) override
    {
        m_inner.reset();
        m_schemeDevice.reset();
        m_seekable    = false;
        m_schemeTrack = false;
        m_sourceTrack = Track{};

        const QUrl sourceUrl{source.filepath};
        const QString songId = streamSongId(sourceUrl);
        const bool schemeTrack = sourceUrl.scheme() == u"foonic"_s;
        m_schemeTrack          = schemeTrack;
        if(!m_innerCreator || songId.isEmpty() || !(schemeTrack || source.device)) {
            return {};
        }

        m_sourceTrack = track;

        m_inner = m_innerCreator();
        if(!m_inner) {
            return {};
        }

        m_inner->setPlaybackHints(playbackHints());

        AudioSource innerSource = source;
        Track innerTrack        = track;
        QUrl httpUrl            = sourceUrl;
        SubsonicStreamDevice* streamDevice = dynamic_cast<SubsonicStreamDevice*>(source.device);

        if(schemeTrack) {
            // Scheme tracks arrive without a device (fooyin only supplies devices for remote
            // sources). Build the real http stream URL from current settings, create the cache
            // device ourselves, and present the inner decoder with the http track so fooyin's
            // remote metadata handling (exact duration adoption) still applies; changedTrack()
            // restores the scheme filepath afterwards.
            m_schemeDevice       = makeSchemeDevice(m_settings, m_streamNetwork, m_cache, songId, httpUrl);
            if(!m_schemeDevice) {
                return {};
            }
            streamDevice                    = m_schemeDevice.get();
            innerSource.device              = m_schemeDevice.get();
            innerSource.remoteStreamDevice  = m_schemeDevice.get();
            innerSource.filepath            = httpUrl.toString();
            innerTrack.setFilePath(httpUrl.toString());
        }

        if(streamDevice) {
            streamDevice->setReadCancellationToken(abortToken());
        }

        // Hand the inner decoder the real track and source: the device hides the URL from it
        // (shouldExposePathToDecoder), and fooyin's remote-track handling then fills in exact
        // stream properties. The API duration is whole seconds, so clear it for direct streams
        // and let FFmpeg derive the exact duration from the container; the engine adopts it via
        // changedTrack(). Transcoded streams keep the API duration because their container
        // size/duration is only an estimate.
        const bool transcoded
            = QUrlQuery{httpUrl}.queryItemValue(u"estimateContentLength"_s) == u"true"_s;
        if(!transcoded) {
            innerTrack.setDuration(0);
        }

        const auto format = m_inner->init(innerSource, innerTrack, options);
        if(!format) {
            qCWarning(SUBSONIC) << "decoder init failed on stream" << (streamDevice ? streamDevice->id() : -1);
            m_inner.reset();
            return {};
        }
        qCDebug(SUBSONIC) << "decoder init: stream" << (streamDevice ? streamDevice->id() : -1) << "innerSeekable"
                          << m_inner->isSeekable() << "concurrent" << m_inner->allowsConcurrentDecoding()
                          << "prebufferMs" << m_inner->playbackPrebufferMs();

        // The inner decoder already derives seekability from this device during probing
        // (its AVIO seek callback exists only for a known-size, non-sequential device).
        m_seekable = m_inner->isSeekable();
        return format;
    }

    void start() override
    {
        if(m_inner) {
            m_inner->start();
        }
    }

    void stop() override
    {
        qCDebug(SUBSONIC) << "decoder stop";
        if(m_inner) {
            m_inner->stop();
        }
    }

    void seek(uint64_t pos) override
    {
        qCDebug(SUBSONIC) << "decoder seek" << pos;
        if(m_inner) {
            m_inner->seek(pos);
        }
    }

    [[nodiscard]] AudioBuffer readBuffer(size_t bytes) override
    {
        return m_inner ? m_inner->readBuffer(bytes) : AudioBuffer{};
    }

    [[nodiscard]] ReadResult readAudio(size_t bytes) override
    {
        return m_inner ? m_inner->readAudio(bytes) : ReadResult::endOfStream();
    }

    [[nodiscard]] QStringList takeWarnings() override
    {
        return m_inner ? m_inner->takeWarnings() : QStringList{};
    }

    [[nodiscard]] bool trackHasChanged() const override
    {
        return m_inner && m_inner->trackHasChanged();
    }

    [[nodiscard]] Track changedTrack() const override
    {
        Track changed = m_inner ? m_inner->changedTrack() : Track{};
        if(!changed.isValid()) {
            return changed;
        }

        // The engine adopts this track wholesale, so keep the identity playback started with,
        // and never let an exact-duration probe on a live/chunked stream erase the API duration.
        if(!m_sourceTrack.filepath().isEmpty()) {
            changed.setFilePath(m_sourceTrack.filepath());
        }
        if(m_schemeTrack || changed.duration() == 0) {
            // Scheme tracks keep the API duration: fooyin compares the current track against
            // the playlist candidate segment by segment (including duration), and an exact
            // duration adopted here would make the same track look like a different segment,
            // blocking the re-prepare its gapless commit relies on. The pipeline splice is
            // sample-driven, so the audible transition stays seamless either way.
            changed.setDuration(m_sourceTrack.duration());
        }
        return changed;
    }

    [[nodiscard]] std::optional<TimedTrackChange> takeTimedTrackChange() override
    {
        return m_inner ? m_inner->takeTimedTrackChange() : std::nullopt;
    }

    [[nodiscard]] int bitrate() const override
    {
        return m_inner ? m_inner->bitrate() : 0;
    }

protected:
    void interruptRead() override
    {
        qCDebug(SUBSONIC) << "decoder interrupt read";
        if(m_inner) {
            m_inner->requestAbort();
        }
    }

    void playbackHintsChanged(PlaybackHints hints) override
    {
        if(m_inner) {
            m_inner->setPlaybackHints(hints);
        }
    }

private:
    DecoderCreator m_innerCreator;
    SettingsManager* m_settings;
    std::shared_ptr<QNetworkAccessManager> m_streamNetwork;
    std::shared_ptr<SessionCache> m_cache;
    // Declared before m_inner so the inner decoder is destroyed while its device is alive.
    std::unique_ptr<SubsonicStreamDevice> m_schemeDevice;
    std::unique_ptr<AudioDecoder> m_inner;
    Track m_sourceTrack;
    bool m_seekable{false};
    bool m_schemeTrack{false};
};

// Reader counterpart of SubsonicDecoder: fooyin supplies no device for scheme tracks, so this
// creates the cache device itself and delegates metadata/cover reading to fooyin's FFmpeg
// reader. HTTP (legacy) tracks delegate unchanged with the provider-supplied device.
class SubsonicReader : public AudioReader
{
public:
    SubsonicReader(ReaderCreator innerCreator, SettingsManager* settings,
                   std::shared_ptr<QNetworkAccessManager> streamNetwork, std::shared_ptr<SessionCache> cache)
        : m_innerCreator{std::move(innerCreator)}
        , m_settings{settings}
        , m_streamNetwork{std::move(streamNetwork)}
        , m_cache{std::move(cache)}
    { }

    [[nodiscard]] QStringList extensions() const override
    {
        return {};
    }

    [[nodiscard]] QStringList supportedSchemes() const override
    {
        return {u"foonic"_s};
    }

    [[nodiscard]] bool supportsRemoteSources() const override
    {
        return true;
    }

    [[nodiscard]] bool canReadCover() const override
    {
        return true;
    }

    [[nodiscard]] bool canWriteMetaData() const override
    {
        return false;
    }

    [[nodiscard]] int subsongCount() const override
    {
        return m_inner ? m_inner->subsongCount() : 1;
    }

    bool init(const AudioSource& source) override
    {
        m_inner.reset();
        m_schemeDevice.reset();
        const QUrl url{source.filepath};
        m_schemeSongId = url.scheme() == u"foonic"_s ? streamSongId(url) : QString{};
        return !m_schemeSongId.isEmpty() || (source.device && !streamSongId(url).isEmpty() && openReader(source));
    }

    bool readTrack(const AudioSource& source, Track& track) override
    {
        return openReader(source) && m_inner->readTrack(m_innerSource, track);
    }

    QByteArray readCover(const AudioSource& source, const Track& track, Track::Cover cover) override
    {
        if(!m_schemeSongId.isEmpty() && cover == Track::Cover::Front) {
            // Fetch artwork directly before opening the audio stream for an embedded-art probe.
            if(auto data = fetchRemoteCover(track); !data.isEmpty()) {
                return data;
            }
        }
        return openReader(source) ? m_inner->readCover(m_innerSource, track, cover) : QByteArray{};
    }

private:
    bool openReader(const AudioSource& source)
    {
        if(m_inner) {
            return true;
        }

        m_innerSource = source;
        if(!m_schemeSongId.isEmpty()) {
            QUrl httpUrl;
            m_schemeDevice = makeSchemeDevice(m_settings, m_streamNetwork, m_cache, m_schemeSongId, httpUrl);
            if(!m_schemeDevice) {
                return false;
            }
            m_innerSource.filepath = httpUrl.toString();
            m_innerSource.device = m_schemeDevice.get();
            m_innerSource.remoteStreamDevice = m_schemeDevice.get();
        }
        m_inner = m_innerCreator();
        if(m_inner && m_inner->init(m_innerSource)) {
            return true;
        }
        m_inner.reset();
        m_schemeDevice.reset();
        return false;
    }

    QByteArray fetchRemoteCover(const Track& track)
    {
        QString coverId = track.extraTag(QLatin1StringView{CoverIdTag}).value(0);
        if(coverId.isEmpty()) {
            // Older scheme tracks stored an authenticated cover URL.
            for(const QString& value : track.extraTag(u"COVERART"_s)) {
                const QUrl url{value};
                if(url.path().endsWith(u"/rest/getCoverArt"_s, Qt::CaseInsensitive)) {
                    coverId = QUrlQuery{url}.queryItemValue(u"id"_s, QUrl::FullyDecoded);
                    if(!coverId.isEmpty()) {
                        break;
                    }
                }
            }
        }
        const auto settings = loadSubsonicSettings(m_settings);
        if(coverId.isEmpty() || !settings.isValid()) {
            return {};
        }

        auto promise = std::make_shared<QPromise<QByteArray>>();
        promise->start();
        QFutureWatcher<QByteArray> watcher;
        QEventLoop loop;
        QObject::connect(&watcher, &QFutureWatcherBase::finished, &loop, &QEventLoop::quit);
        watcher.setFuture(promise->future());
        QTimer::singleShot(10000, &loop, &QEventLoop::quit);
        QMetaObject::invokeMethod(m_streamNetwork.get(), [network = m_streamNetwork, settings, coverId, promise] {
            auto* reply = SubsonicClient{network, settings}.getCoverArt(coverId, settings.coverArtSize);
            QObject::connect(reply, &QNetworkReply::finished, reply, [promise, reply] {
                promise->addResult(reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray{});
                promise->finish();
            });
        });
        loop.exec();
        if(!watcher.isFinished()) {
            return {};
        }
        QByteArray data = watcher.result();
        QBuffer buffer{&data};
        buffer.open(QIODevice::ReadOnly);
        return QImageReader::imageFormat(&buffer).isEmpty() ? QByteArray{} : data;
    }

    ReaderCreator m_innerCreator;
    SettingsManager* m_settings;
    std::shared_ptr<QNetworkAccessManager> m_streamNetwork;
    std::shared_ptr<SessionCache> m_cache;
    // Declared before m_inner so the inner reader is destroyed while its device is alive.
    std::unique_ptr<SubsonicStreamDevice> m_schemeDevice;
    std::unique_ptr<AudioReader> m_inner;
    AudioSource m_innerSource;
    QString m_schemeSongId;
};
} // namespace

void registerSubsonicRemotePlayback(const std::shared_ptr<AudioLoader>& loader,
                                    std::shared_ptr<NetworkAccessManager> network, SettingsManager* settings,
                                    std::shared_ptr<SessionCache> cache)
{
    if(!loader || !network) {
        return;
    }

    // Stream transfers use the dedicated manager/thread above; the fallback provider for other
    // remote sources keeps fooyin's shared manager. Copy fooyin's effective proxy (its factory
    // reflects the user's Networking proxy settings) so streaming follows the same routing.
    auto& streamResources = streamNetworkResources();
    if(network->proxyFactory()) {
        const auto proxies = network->proxyFactory()->queryProxy(QNetworkProxyQuery{});
        if(!proxies.isEmpty()) {
            streamResources.manager->setProxy(proxies.first());
        }
    }
    const std::shared_ptr<QNetworkAccessManager> streamNetwork{streamResources.manager,
                                                               [](QNetworkAccessManager*) {}};

    auto fallback = std::make_shared<RemoteIoService>(network, settings);
    const auto decoderCache = cache;
    loader->setRemoteSourceProvider(std::make_shared<SubsonicRemoteSourceProvider>(
        streamNetwork, std::move(fallback), settings, std::move(cache)));

    DecoderCreator ffmpeg;
    for(const auto& entry : loader->decoders()) {
        if(entry.name.compare(u"FFmpeg"_s, Qt::CaseInsensitive) == 0) {
            ffmpeg = entry.creator;
            break;
        }
    }
    if(!ffmpeg) {
        qCWarning(SUBSONIC) << "FFmpeg decoder not found; Subsonic remote seeking is unavailable";
        return;
    }

    // Priority 0 is only the initial placement. Fooyin restores the user's saved decoder order
    // (Engine/DecoderState) after plugins initialise; do not fight it on every startup.
    loader->addDecoder(u"Foonic Remote"_s, [ffmpeg, settings, streamNetwork, decoderCache] {
        return std::make_unique<SubsonicDecoder>(ffmpeg, settings, streamNetwork, decoderCache);
    }, 0);

    ReaderCreator ffmpegReader;
    for(const auto& entry : loader->readers()) {
        if(entry.name.compare(u"FFmpeg"_s, Qt::CaseInsensitive) == 0) {
            ffmpegReader = entry.creator;
            break;
        }
    }
    if(ffmpegReader) {
        loader->addReader(u"Foonic Remote"_s, [ffmpegReader, settings, streamNetwork, decoderCache] {
            return std::make_unique<SubsonicReader>(ffmpegReader, settings, streamNetwork, decoderCache);
        }, 0);
    }
    else {
        qCWarning(SUBSONIC) << "FFmpeg reader not found; Subsonic cover/metadata reading is unavailable";
    }
}
} // namespace Fooyin::Subsonic
