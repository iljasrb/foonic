/*
 * Fooyin Subsonic plugin
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "subsonicbrowser.h"

#include "subsonicclient.h"
#include "subsoniclibrarydownloader.h"
#include "subsonicsettings.h"
#include "subsonicstreamutils.h"
#include "subsonictrack.h"

#include <core/network/networkaccessmanager.h>
#include <core/player/playercontroller.h>
#include <gui/guiconstants.h>
#include <gui/iconloader.h>
#include <gui/playlist/playlistinteractor.h>
#include <gui/trackmimedata.h>
#include <gui/widgets/autoheaderview.h>
#include <gui/widgets/elidedlabel.h>

#include <utils/id.h>
#include <utils/settings/settingsdialogcontroller.h>

#include <QActionGroup>
#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFont>
#include <QHBoxLayout>
#include <QIcon>
#include <QImageReader>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QNetworkReply>
#include <QPersistentModelIndex>
#include <QPixmap>
#include <QPixmapCache>
#include <QSaveFile>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

#include <algorithm>

using namespace Qt::StringLiterals;

namespace {
constexpr int KindRole   = Qt::UserRole;
constexpr int IdRole     = Qt::UserRole + 1;
constexpr int JsonRole   = Qt::UserRole + 2;
constexpr int LoadedRole = Qt::UserRole + 3;
constexpr int ThumbnailSize = 96;
// Navidrome asks clients to send only a few getCoverArt requests at a time (HTTP 429 beyond that).
constexpr int MaxCoverRequests = 4;

enum ItemKind : uint8_t
{
    Placeholder = 0,
    Artist      = 1,
    Album       = 2,
    Song        = 3,
    ResultHeader = 4,
    PlaylistNode = 5,
    LoadMore     = 6,
};

// Cap concurrent playlist-entry requests during a search scan so a large playlist library doesn't
// flood the server.
constexpr int MaxPlaylistFetches = 4;
// Page size for getAlbumList2 album listings (the "Load more" row fetches the next page).
constexpr int AlbumPageSize = 100;
constexpr int SearchSongPageSize = 60;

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

qint64 songSize(const QJsonObject& song)
{
    return static_cast<qint64>(song.value(u"size"_s).toDouble());
}


// Stable identity of an expandable tree item, used to remember open/closed state across refreshes.
QString expansionKey(const QTreeWidgetItem* item)
{
    const int kind = item->data(0, KindRole).toInt();
    if(kind != Artist && kind != Album && kind != PlaylistNode) {
        return {};
    }
    return QString::number(kind) + u":"_s + item->data(0, IdRole).toString();
}

struct FilterTerm
{
    QString field; // empty = match any field
    QString value;
    bool negated{false};
};

// Splits the filter into field-scoped/negated terms. In Contains mode, plain words are joined back
// into one phrase so they must appear together; in the word modes they stay separate.
QList<FilterTerm> parseFilter(const QString& text, Fooyin::Subsonic::MatchMode mode)
{
    static const QSet<QString> knownFields
        = {u"artist"_s, u"album"_s, u"title"_s, u"genre"_s, u"playlist"_s, u"year"_s};

    QStringList words;
    QString current;
    bool inQuotes{false};
    for(const QChar ch : text) {
        if(ch == u'"') {
            inQuotes = !inQuotes;
            continue;
        }
        if(ch.isSpace() && !inQuotes) {
            if(!current.isEmpty()) {
                words.push_back(current);
                current.clear();
            }
            continue;
        }
        current += ch;
    }
    if(!current.isEmpty()) {
        words.push_back(current);
    }

    QList<FilterTerm> terms;
    QString barePhrase;
    for(QString word : words) {
        FilterTerm term;
        if(word.size() > 1 && word.startsWith(u'-')) {
            term.negated = true;
            word.remove(0, 1);
        }
        const int colon = word.indexOf(u':');
        if(colon > 0) {
            const QString field = word.left(colon).toLower();
            if(knownFields.contains(field)) {
                term.field = field;
                word       = word.mid(colon + 1);
            }
        }
        if(word.isEmpty()) {
            continue;
        }
        if(mode == Fooyin::Subsonic::MatchMode::Contains && !term.negated && term.field.isEmpty()) {
            if(!barePhrase.isEmpty()) {
                barePhrase += u' ';
            }
            barePhrase += word;
            continue;
        }
        term.value = word;
        terms.push_back(term);
    }
    if(!barePhrase.isEmpty()) {
        FilterTerm phrase;
        phrase.value = barePhrase;
        terms.push_front(phrase);
    }
    return terms;
}

QString serverQueryFor(const QList<FilterTerm>& terms)
{
    QStringList parts;
    for(const FilterTerm& term : terms) {
        if(!term.negated && !term.value.isEmpty()) {
            parts.push_back(term.value);
        }
    }
    return parts.join(u' ');
}

bool needsLocalMatching(const QList<FilterTerm>& terms, Fooyin::Subsonic::MatchMode mode)
{
    return mode != Fooyin::Subsonic::MatchMode::Contains
        || std::any_of(terms.cbegin(), terms.cend(), [](const FilterTerm& term) {
               return term.negated || !term.field.isEmpty();
           });
}

bool termMatches(const FilterTerm& term, const QHash<QString, QString>& fields)
{
    if(term.field.isEmpty()) {
        for(const QString& value : fields) {
            if(value.contains(term.value, Qt::CaseInsensitive)) {
                return true;
            }
        }
        return false;
    }
    return fields.value(term.field).contains(term.value, Qt::CaseInsensitive);
}

bool matchesFilter(const QList<FilterTerm>& terms, Fooyin::Subsonic::MatchMode mode,
                   const QHash<QString, QString>& fields)
{
    if(terms.isEmpty()) {
        return true;
    }
    bool anyPositive{false};
    bool positive{mode != Fooyin::Subsonic::MatchMode::AnyWord}; // AND starts true, OR starts false
    for(const FilterTerm& term : terms) {
        const bool matched = termMatches(term, fields);
        if(term.negated) {
            if(matched) {
                return false;
            }
            continue;
        }
        anyPositive = true;
        positive    = (mode == Fooyin::Subsonic::MatchMode::AnyWord) ? (positive || matched) : (positive && matched);
    }
    return anyPositive ? positive : true;
}

QHash<QString, QString> artistFields(const QJsonObject& artist)
{
    return {{u"artist"_s, artist.value(u"name"_s).toString()}};
}

QHash<QString, QString> albumFields(const QJsonObject& album)
{
    return {{u"album"_s, album.value(u"name"_s).toString()}, {u"artist"_s, album.value(u"artist"_s).toString()}};
}

QHash<QString, QString> songFields(const QJsonObject& song)
{
    QHash<QString, QString> fields;
    fields[u"title"_s]  = song.value(u"title"_s).toString();
    fields[u"artist"_s] = song.value(u"artist"_s).toString();
    fields[u"album"_s]  = song.value(u"album"_s).toString();
    fields[u"genre"_s]  = song.value(u"genre"_s).toString();
    fields[u"year"_s]   = QString::number(song.value(u"year"_s).toInt());
    return fields;
}

QHash<QString, QString> playlistFields(const QJsonObject& playlist, const QJsonArray& entries)
{
    QHash<QString, QString> fields;
    fields[u"playlist"_s] = playlist.value(u"name"_s).toString();

    QString titles;
    QString artists;
    QString albums;
    for(const QJsonValue& value : entries) {
        const QJsonObject entry = value.toObject();
        titles += entry.value(u"title"_s).toString() + u' ';
        artists += entry.value(u"artist"_s).toString() + u' ';
        albums += entry.value(u"album"_s).toString() + u' ';
    }
    if(!titles.isEmpty()) {
        fields[u"title"_s] = titles;
    }
    if(!artists.isEmpty()) {
        fields[u"artist"_s] = artists;
    }
    if(!albums.isEmpty()) {
        fields[u"album"_s] = albums;
    }
    return fields;
}

class SubsonicTreeWidget : public QTreeWidget
{
public:
    using QTreeWidget::QTreeWidget;

    std::function<Fooyin::TrackList(const QList<QTreeWidgetItem*>&)> mimeDataProvider;
    // Returns true if @p items are ready to drag; otherwise starts a fetch and returns false. The
    // owner then calls resumeDrag() when it finishes, or cancelDragFetch() if the drag is abandoned.
    std::function<bool(const QList<QTreeWidgetItem*>&)> dragDataReady;
    std::function<void()> cancelDragFetch;

    void resumeDrag()
    {
        if(m_pendingActions == Qt::IgnoreAction) {
            return;
        }
        const Qt::DropActions actions = m_pendingActions;
        m_pendingActions              = Qt::IgnoreAction;
        QTreeWidget::startDrag(actions);
    }

protected:
    QMimeData* mimeData(const QList<QTreeWidgetItem*>& items) const override
    {
        if(mimeDataProvider) {
            if(auto tracks = mimeDataProvider(items); !tracks.empty()) {
                return new Fooyin::TrackMimeData{std::move(tracks)};
            }
        }
        return QTreeWidget::mimeData(items);
    }

    void startDrag(Qt::DropActions supportedActions) override
    {
        if(m_pendingActions != Qt::IgnoreAction) {
            return; // already waiting on a fetch triggered by an earlier move
        }
        if(dragDataReady && !dragDataReady(selectedItems())) {
            m_pendingActions = supportedActions;
            return;
        }
        QTreeWidget::startDrag(supportedActions);
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if(m_pendingActions != Qt::IgnoreAction) {
            m_pendingActions = Qt::IgnoreAction; // drag abandoned before its data arrived
            if(cancelDragFetch) {
                cancelDragFetch();
            }
        }
        QTreeWidget::mouseReleaseEvent(event);
    }

private:
    Qt::DropActions m_pendingActions{Qt::IgnoreAction};
};
} // namespace

namespace Fooyin::Subsonic {

namespace {
// OpenSubsonic sortName drops leading articles ("The Beatles" -> "Beatles").
QString artistSortName(const QJsonObject& artist)
{
    const QString sortName = artist.value(u"sortName"_s).toString();
    return sortName.isEmpty() ? artist.value(u"name"_s).toString() : sortName;
}

void sortArtists(QList<QJsonObject>& artists, ArtistSort mode)
{
    switch(mode) {
        case ArtistSort::ServerOrder:
            return;
        case ArtistSort::Name:
        case ArtistSort::NameDescending:
            std::stable_sort(artists.begin(), artists.end(), [mode](const QJsonObject& a, const QJsonObject& b) {
                const int cmp = artistSortName(a).compare(artistSortName(b), Qt::CaseInsensitive);
                return mode == ArtistSort::Name ? cmp < 0 : cmp > 0;
            });
            return;
        case ArtistSort::AlbumCount:
            std::stable_sort(artists.begin(), artists.end(), [](const QJsonObject& a, const QJsonObject& b) {
                return a.value(u"albumCount"_s).toInt() > b.value(u"albumCount"_s).toInt();
            });
            return;
    }
}

qint64 isoTimestamp(const QJsonObject& object, const QString& field)
{
    return QDateTime::fromString(object.value(field).toString(), Qt::ISODate).toMSecsSinceEpoch();
}

void sortPlaylists(QList<QJsonObject>& playlists, PlaylistSort mode)
{
    switch(mode) {
        case PlaylistSort::ServerOrder:
            return;
        case PlaylistSort::Name:
            std::stable_sort(playlists.begin(), playlists.end(), [](const QJsonObject& a, const QJsonObject& b) {
                return a.value(u"name"_s).toString().compare(b.value(u"name"_s).toString(), Qt::CaseInsensitive) < 0;
            });
            return;
        case PlaylistSort::Created:
        case PlaylistSort::Changed: {
            const QString field = (mode == PlaylistSort::Created) ? u"created"_s : u"changed"_s;
            std::stable_sort(playlists.begin(), playlists.end(), [field](const QJsonObject& a, const QJsonObject& b) {
                return isoTimestamp(a, field) > isoTimestamp(b, field); // newest first
            });
            return;
        }
    }
}

QList<QJsonObject> sortedAlbums(const QJsonArray& array, AlbumSort mode)
{
    QList<QJsonObject> albums;
    albums.reserve(array.size());
    for(const QJsonValue& value : array) {
        albums.push_back(value.toObject());
    }

    switch(mode) {
        case AlbumSort::ServerOrder:
            return albums;
        case AlbumSort::Name:
            std::stable_sort(albums.begin(), albums.end(), [](const QJsonObject& a, const QJsonObject& b) {
                return a.value(u"name"_s).toString().compare(b.value(u"name"_s).toString(), Qt::CaseInsensitive) < 0;
            });
            return albums;
        case AlbumSort::Year:
            std::stable_sort(albums.begin(), albums.end(), [](const QJsonObject& a, const QJsonObject& b) {
                return a.value(u"year"_s).toInt() < b.value(u"year"_s).toInt();
            });
            return albums;
        case AlbumSort::SongCount:
            std::stable_sort(albums.begin(), albums.end(), [](const QJsonObject& a, const QJsonObject& b) {
                return a.value(u"songCount"_s).toInt() > b.value(u"songCount"_s).toInt();
            });
            return albums;
        default:
            return albums; // server-ordered lists are shown as returned
    }
}

// getAlbumList2 type for a server-side album list, empty for the local per-artist sorts.
QString serverAlbumType(AlbumSort mode)
{
    switch(mode) {
        case AlbumSort::Newest:
            return u"newest"_s;
        case AlbumSort::Recent:
            return u"recent"_s;
        case AlbumSort::Frequent:
            return u"frequent"_s;
        case AlbumSort::Highest:
            return u"highest"_s;
        case AlbumSort::Starred:
            return u"starred"_s;
        default:
            return {};
    }
}
} // namespace
SubsonicBrowser::SubsonicBrowser(std::shared_ptr<NetworkAccessManager> network, PlaylistInteractor* interactor,
                                 SubsonicLibraryDownloader* libraryDownloads, SettingsManager* settings,
                                 QWidget* parent)
    : QWidget{parent}
    , m_interactor{interactor}
    , m_libraryDownloads{libraryDownloads}
    , m_settings{settings}
    , m_client{new SubsonicClient{std::move(network), loadSubsonicSettings(settings), this}}
    , m_status{new ElidedLabel{this}}
    , m_tree{new SubsonicTreeWidget{this}}
{
    // Restore the saved sort choices (values are clamped in case the settings file was edited).
    const auto savedSort = [this](const QString& key, int maxValue) {
        return std::clamp(m_settings->value(key).toInt(), 0, maxValue);
    };
    m_artistSort = static_cast<ArtistSort>(
        savedSort(u"Subsonic/ArtistSort"_s, static_cast<int>(ArtistSort::AlbumCount)));
    m_albumSort = static_cast<AlbumSort>(savedSort(u"Subsonic/AlbumSort"_s, static_cast<int>(AlbumSort::Starred)));
    m_playlistSort = static_cast<PlaylistSort>(
        savedSort(u"Subsonic/PlaylistSort"_s, static_cast<int>(PlaylistSort::Changed)));
    m_albumListTitle = albumSortLabel(m_albumSort);

    auto* tree = static_cast<SubsonicTreeWidget*>(m_tree);
    tree->mimeDataProvider = [this](const QList<QTreeWidgetItem*>& items) { return tracksForDrag(items); };
    tree->dragDataReady  = [this](const QList<QTreeWidgetItem*>& items) { return ensureDragData(items); };
    tree->cancelDragFetch = [this] { cancelDragFetch(); };

    if(m_libraryDownloads) {
        connect(m_libraryDownloads, &SubsonicLibraryDownloader::progress, this,
                [this](int completed, int total, int percent, const QString& current) {
                    const QString progress = percent >= 0 ? tr(" (%1%)").arg(percent) : QString{};
                    setStatus(tr("Downloading %1/%2%3: %4")
                                  .arg(completed + 1)
                                  .arg(total)
                                  .arg(progress)
                                  .arg(current));
                });
        connect(m_libraryDownloads, &SubsonicLibraryDownloader::finished, this,
                [this](int completed, int failed) {
                    setStatus(failed > 0 ? tr("Downloaded %1 track(s); %2 failed.").arg(completed).arg(failed)
                                        : tr("Downloaded %1 track(s) to the library.").arg(completed));
                });
        connect(m_libraryDownloads, &SubsonicLibraryDownloader::warning, this,
                [this](const QString& message) { setStatus(message); });
        connect(m_libraryDownloads, &SubsonicLibraryDownloader::downloaded, this,
                [this](const QString& songId, const QJsonObject&, const QString&) {
                    m_downloadedCache.remove(songId); // re-probe this one, then refresh the column
                    updateDownloadedColumn();
                });
    }

    auto* refreshButton = new QToolButton{this};
    refreshButton->setText(tr("Refresh"));
    refreshButton->setToolTip(tr("Refresh server library"));
    refreshButton->setAccessibleName(refreshButton->text());
    Gui::setThemeIcon(refreshButton, Constants::Icons::RescanLibrary);

    m_setupButton = new QToolButton{this};
    m_setupButton->setText(tr("Set up server…"));
    m_setupButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    connect(m_setupButton, &QToolButton::clicked, this, &SubsonicBrowser::openSettings);

    m_filter = new QLineEdit{this};
    m_filter->setPlaceholderText(tr("Search server…"));
    m_filter->setAccessibleName(tr("Search server"));
    m_filter->setClearButtonEnabled(true);
    m_filter->setToolTip(tr("Search artists, albums, songs and playlists.\n"
                            "Fields: artist: album: title: genre: playlist: year:\n"
                            "Prefix a term with '-' to exclude it."));

    auto* optionsButton = new QToolButton{this};
    optionsButton->setPopupMode(QToolButton::InstantPopup);
    optionsButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    optionsButton->setText(tr("View"));
    optionsButton->setToolTip(tr("Browse, sort and search options"));

    auto* options = new QMenu{optionsButton};
    QMenu* discover = options->addMenu(tr("Discover"));
    connect(discover->addAction(tr("Random songs")), &QAction::triggered, this, [this] { discoverSongs(false); });
    connect(discover->addAction(tr("Starred songs")), &QAction::triggered, this, [this] { discoverSongs(true); });

    QMenu* search = options->addMenu(tr("Search options"));
    QMenu* searchInMenu = search->addMenu(tr("Search in"));
    const auto addScope = [this, searchInMenu](const QString& text, bool& flag) {
        auto* action = searchInMenu->addAction(text);
        action->setCheckable(true);
        action->setChecked(flag);
        m_scopeActions.push_back({action, &flag});
        connect(action, &QAction::toggled, this, [this, flagPtr = &flag](bool on) {
            *flagPtr = on;
            applyFilter();
        });
    };
    addScope(tr("Artists"), m_searchArtists);
    addScope(tr("Albums"), m_searchAlbums);
    addScope(tr("Songs"), m_searchSongs);
    addScope(tr("Playlists"), m_searchPlaylists);

    QMenu* matchMenu = search->addMenu(tr("Matching"));
    auto* matchGroup = new QActionGroup{matchMenu};
    matchGroup->setExclusive(true);
    const auto addMatch = [this, matchMenu, matchGroup](const QString& text, MatchMode mode) {
        auto* action = matchMenu->addAction(text);
        action->setCheckable(true);
        action->setChecked(m_matchMode == mode);
        action->setData(static_cast<int>(mode));
        m_matchActions.push_back(action);
        matchGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, mode] {
            m_matchMode = mode;
            applyFilter();
        });
    };
    addMatch(tr("Contains"), MatchMode::Contains);
    addMatch(tr("All words"), MatchMode::AllWords);
    addMatch(tr("Any word"), MatchMode::AnyWord);

    search->addSeparator();
    connect(search->addAction(tr("Reset search")), &QAction::triggered, this, &SubsonicBrowser::clearFilter);

    options->addSeparator();
    QMenu* artistSortMenu = options->addMenu(tr("Sort artists"));
    auto* sortGroup = new QActionGroup{artistSortMenu};
    sortGroup->setExclusive(true);
    const auto addSort = [this, artistSortMenu, sortGroup](const QString& text, ArtistSort mode) {
        auto* action = artistSortMenu->addAction(text);
        action->setCheckable(true);
        action->setChecked(m_artistSort == mode);
        sortGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, mode] {
            m_artistSort = mode;
            m_settings->set(u"Subsonic/ArtistSort"_s, static_cast<int>(mode));
            if(!m_filterMode) {
                rebuildArtistTree();
            }
        });
    };
    addSort(tr("Server order"), ArtistSort::ServerOrder);
    addSort(tr("Name (A-Z)"), ArtistSort::Name);
    addSort(tr("Name (Z-A)"), ArtistSort::NameDescending);
    addSort(tr("Most albums"), ArtistSort::AlbumCount);

    QMenu* playlistSortMenu = options->addMenu(tr("Sort playlists"));
    auto* playlistSortGroup = new QActionGroup{playlistSortMenu};
    playlistSortGroup->setExclusive(true);
    const auto addPlaylistSort = [this, playlistSortMenu, playlistSortGroup](const QString& text,
                                                                            PlaylistSort mode) {
        auto* action = playlistSortMenu->addAction(text);
        action->setCheckable(true);
        action->setChecked(m_playlistSort == mode);
        playlistSortGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, mode] {
            m_playlistSort = mode;
            m_settings->set(u"Subsonic/PlaylistSort"_s, static_cast<int>(mode));
            if(!m_filterMode) {
                rebuildArtistTree();
            }
        });
    };
    addPlaylistSort(tr("Server order"), PlaylistSort::ServerOrder);
    addPlaylistSort(tr("Name (A-Z)"), PlaylistSort::Name);
    addPlaylistSort(tr("Recently created"), PlaylistSort::Created);
    addPlaylistSort(tr("Recently changed"), PlaylistSort::Changed);

    QMenu* albumsMenu = options->addMenu(tr("Sort albums"));
    auto* albumSortGroup = new QActionGroup{albumsMenu};
    albumSortGroup->setExclusive(true);
    const auto addAlbumSort = [this, albumsMenu, albumSortGroup](const QString& text, AlbumSort mode) {
        auto* action = albumsMenu->addAction(text);
        action->setCheckable(true);
        action->setChecked(m_albumSort == mode);
        albumSortGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, mode] {
            m_albumSort      = mode;
            m_albumListTitle = albumSortLabel(mode);
            m_settings->set(u"Subsonic/AlbumSort"_s, static_cast<int>(mode));
            if(!m_filterMode) {
                rebuildArtistTree();
            }
        });
    };
    albumsMenu->addSection(tr("Inside each artist"));
    addAlbumSort(tr("Server order"), AlbumSort::ServerOrder);
    addAlbumSort(tr("Name (A-Z)"), AlbumSort::Name);
    addAlbumSort(tr("Release year"), AlbumSort::Year);
    addAlbumSort(tr("Most songs"), AlbumSort::SongCount);
    albumsMenu->addSection(tr("Whole view from server"));
    for(const AlbumSort mode : {AlbumSort::Newest, AlbumSort::Recent, AlbumSort::Frequent, AlbumSort::Highest,
                                AlbumSort::Starred}) {
        addAlbumSort(albumSortLabel(mode), mode);
    }
    options->addSeparator();
    connect(options->addAction(tr("Foonic settings…")), &QAction::triggered, this, &SubsonicBrowser::openSettings);
    optionsButton->setMenu(options);

    m_filterTimer = new QTimer{this};
    m_filterTimer->setSingleShot(true);
    m_filterTimer->setInterval(150);

    auto* toolbar = new QHBoxLayout;
    toolbar->addWidget(m_filter, 1);
    toolbar->addWidget(m_setupButton);
    toolbar->addWidget(refreshButton);
    toolbar->addWidget(optionsButton);

    auto* header = new AutoHeaderView{Qt::Horizontal, m_tree};
    m_tree->setHeader(header);
    m_tree->setHeaderLabels({tr("Name"), tr("Artist"), tr("Album"), tr("Length"), tr("Size"), tr("Downloaded")});
    m_tree->setUniformRowHeights(true);
    m_tree->setIconSize(QSize{24, 24});
    m_tree->setAlternatingRowColors(true);
    m_tree->setRootIsDecorated(true);
    header->setStretchLastSection(true);
    header->setStretchEnabled(true);
    header->setHeaderSectionWidths({{0, 0.50}, {1, 0.12}, {2, 0.14}, {3, 0.10}, {4, 0.06}, {5, 0.08}});
    for(int column : {1, 2, 4, 5}) {
        header->hideHeaderSection(column);
    }

    const QByteArray defaultColumns = header->saveHeaderState(false);
    const auto columnsSetting = QLatin1StringView{BrowserColumnsSetting};
    const auto restoreColumns = [header, defaultColumns](const QVariant& value) {
        QByteArray state = value.toByteArray();
        if(state.isEmpty()) {
            state = defaultColumns;
        }
        if(state != header->saveHeaderState(false)) {
            header->restoreHeaderState(state, false);
        }
    };
    restoreColumns(m_settings->value(columnsSetting));
    m_settings->subscribe(columnsSetting, header, restoreColumns);
    connect(header, &AutoHeaderView::layoutEdited, this, [this, header, columnsSetting] {
        if(m_settings->set(columnsSetting, header->saveHeaderState(false))) {
            m_settings->storeSettings();
        }
    });

    m_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tree->setDragEnabled(true);
    m_tree->setDragDropMode(QAbstractItemView::DragOnly);
    m_tree->setDefaultDropAction(Qt::CopyAction);
    m_tree->setToolTip(tr("Drag artists, albums or songs onto a playlist."));

    auto* layout = new QVBoxLayout{this};
    layout->setContentsMargins({});
    layout->setSpacing(4);
    layout->addLayout(toolbar);
    layout->addWidget(m_tree, 1);
    layout->addWidget(m_status);

    connect(refreshButton, &QToolButton::clicked, this, &SubsonicBrowser::refresh);
    connect(m_filterTimer, &QTimer::timeout, this, &SubsonicBrowser::applyFilter);
    connect(m_filter, &QLineEdit::textChanged, this, [this](const QString& text) {
        m_filterText = text.trimmed();
        m_filterTimer->start();
    });
    connect(m_tree, &QTreeWidget::itemExpanded, this, &SubsonicBrowser::onExpanded);
    connect(m_tree, &QTreeWidget::itemCollapsed, this, &SubsonicBrowser::onCollapsed);
    connect(m_tree, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item, int) {
        if(item && item->data(0, KindRole).toInt() == LoadMore) {
            const QString type = serverAlbumType(m_albumSort);
            if(!type.isEmpty() && !m_albumListLoading) {
                showServerAlbumList(type, m_albumListLoaded);
            }
            return;
        }
        ensureChildrenLoaded(item);
    });
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item, int) {
        if(!item) {
            return;
        }
        if(item->data(0, KindRole).toInt() == Song) {
            auto state    = std::make_shared<GatherState>();
            state->action = BrowserAction::Play;
            gatherTracks({item}, state);
        } else {
            item->setExpanded(true);
        }
    });

    m_scrollRestoreTimer = new QTimer{this};
    m_scrollRestoreTimer->setSingleShot(true);
    connect(m_scrollRestoreTimer, &QTimer::timeout, this, [this] { m_pendingScroll = -1; });

    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this, &SubsonicBrowser::showContextMenu);
    m_tree->header()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree->header(), &QWidget::customContextMenuRequested, this, &SubsonicBrowser::showHeaderMenu);

    // Refresh once the (modeless) settings dialog is closed so config changes take effect.
    if(auto* controller = m_settings->settingsDialog()) {
        connect(controller, &SettingsDialogController::closing, this,
                [this, previous = loadSubsonicSettings(m_settings)]() mutable {
            const auto current = loadSubsonicSettings(m_settings);
            if(current == previous) {
                return;
            }
            previous = current;
            refresh();
        });
    }

    refresh();
}

void SubsonicBrowser::refresh()
{
    ++m_generation;
    ++m_searchGeneration;
    // Remember where the user was so the rebuilt (and lazily reloaded) tree can restore it.
    m_pendingScroll = m_tree->verticalScrollBar()->value();
    clearTree();
    m_artists.clear();
    m_playlists.clear();
    m_playlistEntries.clear();
    m_downloadedCache.clear();
    m_playlistScanQueue.clear();
    ++m_playlistScanToken; // cancel any scan still in flight
    m_searchResultReady = false;
    m_searchSongMatches.clear();
    m_searchSongOffset = 0;
    m_albumsByArtist.clear();
    m_songsByAlbum.clear();
    m_filterMode = false;

    const SubsonicSettings settings = loadSubsonicSettings(m_settings);
    m_setupButton->setVisible(!settings.isValid());
    m_filter->setEnabled(settings.isValid());
    if(!settings.isValid()) {
        setStatus(tr("Set up a Subsonic server to get started."));
        return;
    }

    m_client->setSettings(settings);
    const QString account = settings.authMode == u"apiKey"_s ? settings.apiKey : settings.username;
    const QByteArray serverKey = QCryptographicHash::hash((settings.server + u'\n' + account).toUtf8(),
                                                         QCryptographicHash::Sha256).toHex();
    m_coverDirectory = QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
        + u"/foonic/thumbnails/"_s + QString::fromLatin1(serverKey);
    QDir{}.mkpath(m_coverDirectory);
    setStatus(tr("Loading artists..."));

    const int generation = m_generation;
    m_client->getPlaylists([this, generation](const QJsonArray& playlists, const QString& error) {
        if(generation != m_generation) {
            return;
        }
        if(!error.isEmpty()) {
            // Not fatal: some servers don't implement getPlaylists.
            qCWarning(SUBSONIC) << "getPlaylists failed:" << error;
            return;
        }
        for(const QJsonValue& value : playlists) {
            m_playlists.push_back(value.toObject());
        }
        if(!m_filterMode) {
            addPlaylistsHeader();
        }
        else {
            startPlaylistScan();
        }
    });

    m_client->getArtists([this, generation](const QJsonArray& artists, const QString& error) {
        if(generation != m_generation) {
            return;
        }
        if(!error.isEmpty()) {
            setStatus(error);
            return;
        }

        m_artists.reserve(artists.size());
        for(const QJsonValue& value : artists) {
            m_artists.push_back(value.toObject());
        }

        if(!m_filterText.isEmpty()) {
            applyFilter();
        }
        else {
            rebuildArtistTree();
        }
    });
}

void SubsonicBrowser::openSettings()
{
    if(auto* controller = m_settings->settingsDialog()) {
        controller->openAtPage(Id{SettingsPageId});
    }
}

void SubsonicBrowser::onExpanded(QTreeWidgetItem* item)
{
    if(const QString key = expansionKey(item); !key.isEmpty()) {
        m_expandedKeys.insert(key);
    }
    ensureChildrenLoaded(item);
    if(item->data(0, KindRole).toInt() == Album) {
        searchMoreAlbumSongs();
    }
}

void SubsonicBrowser::onCollapsed(QTreeWidgetItem* item)
{
    if(const QString key = expansionKey(item); !key.isEmpty()) {
        m_expandedKeys.remove(key);
    }
}

void SubsonicBrowser::restoreExpansion(QTreeWidgetItem* parent)
{
    const int count = parent ? parent->childCount() : m_tree->topLevelItemCount();
    for(int i{0}; i < count; ++i) {
        QTreeWidgetItem* child = parent ? parent->child(i) : m_tree->topLevelItem(i);
        const QString key      = expansionKey(child);
        if(!key.isEmpty() && m_expandedKeys.contains(key)) {
            child->setExpanded(true); // re-triggers the lazy load, which restores deeper levels
        }
    }
    scheduleScrollRestore();
}

void SubsonicBrowser::scheduleScrollRestore()
{
    if(m_pendingScroll < 0) {
        return;
    }

    // Content keeps growing as children load asynchronously, so keep re-applying the offset until the
    // tree settles, then forget it.
    QTimer::singleShot(0, this, [this] {
        if(m_pendingScroll >= 0) {
            m_tree->verticalScrollBar()->setValue(m_pendingScroll);
        }
    });
    m_scrollRestoreTimer->start(1200);
}

void SubsonicBrowser::ensureChildrenLoaded(QTreeWidgetItem* item, bool expand)
{
    if(!item || item->data(0, LoadedRole).toBool()) {
        return;
    }

    const int kind = item->data(0, KindRole).toInt();
    if(kind != Artist && kind != Album && kind != PlaylistNode) {
        return;
    }

    item->setData(0, LoadedRole, false);
    loadChildren(item, kind, item->data(0, IdRole).toString(), {}, expand);
}

bool SubsonicBrowser::ensureDragData(const QList<QTreeWidgetItem*>& items)
{
    QStringList albumIds;
    QStringList playlistIds;
    QStringList artistIds;

    std::function<void(const QList<QTreeWidgetItem*>&)> scan = [&](const QList<QTreeWidgetItem*>& list) {
        for(QTreeWidgetItem* item : list) {
            if(!item) {
                continue;
            }
            const QString id = item->data(0, IdRole).toString();
            const int kind   = item->data(0, KindRole).toInt();
            if(kind == Album) {
                if(!m_songsByAlbum.contains(id) && !albumIds.contains(id)) {
                    albumIds.push_back(id);
                }
            } else if(kind == PlaylistNode) {
                if(!m_playlistEntries.contains(id) && !playlistIds.contains(id)) {
                    playlistIds.push_back(id);
                }
            } else if(kind == Artist) {
                if(!m_albumsByArtist.contains(id) && !artistIds.contains(id)) {
                    artistIds.push_back(id);
                }
            } else if(kind == ResultHeader) {
                QList<QTreeWidgetItem*> children;
                for(int i{0}; i < item->childCount(); ++i) {
                    children.push_back(item->child(i));
                }
                scan(children);
            }
        }
    };
    scan(items);

    if(albumIds.isEmpty() && playlistIds.isEmpty() && artistIds.isEmpty()) {
        return true; // everything already cached: start the drag now
    }
    if(m_dragFetching) {
        return false; // a fetch is already in flight from an earlier drag attempt
    }
    m_dragFetching = true;
    const int token = ++m_dragFetchToken;

    auto remaining = std::make_shared<int>(0);
    auto finish    = [this, remaining, token] {
        if(token != m_dragFetchToken) {
            return; // superseded by a newer drag or cancelled
        }
        if(--*remaining == 0) {
            m_dragFetching = false;
            static_cast<SubsonicTreeWidget*>(m_tree)->resumeDrag();
        }
    };

    for(const QString& id : albumIds) {
        ++*remaining;
        m_client->getAlbum(id, [this, id, finish](const QJsonObject& object, const QString& error) {
            // Cache even on error (empty) so a failed album isn't retried on the next drag.
            m_songsByAlbum.insert(id, error.isEmpty() ? asArray(object.value(u"song"_s)) : QJsonArray{});
            finish();
        });
    }
    for(const QString& id : playlistIds) {
        ++*remaining;
        m_client->getPlaylist(id, [this, id, finish](const QJsonObject& object, const QString& error) {
            m_playlistEntries.insert(id, error.isEmpty() ? asArray(object.value(u"entry"_s)) : QJsonArray{});
            finish();
        });
    }
    for(const QString& id : artistIds) {
        ++*remaining;
        m_client->getArtist(id, [this, id, finish, remaining](const QJsonObject& object, const QString& error) {
            const QJsonArray albums = error.isEmpty() ? asArray(object.value(u"album"_s)) : QJsonArray{};
            // tracksForDrag builds an artist from this cache; without it the first drag found no
            // tracks until the async tree load finished.
            m_albumsByArtist.insert(id, albums);
            for(const QJsonValue& album : albums) {
                const QString albumId = album.toObject().value(u"id"_s).toString();
                if(albumId.isEmpty() || m_songsByAlbum.contains(albumId)) {
                    continue;
                }
                ++*remaining;
                m_client->getAlbum(albumId, [this, albumId, finish](const QJsonObject& a, const QString& e) {
                    m_songsByAlbum.insert(albumId, e.isEmpty() ? asArray(a.value(u"song"_s)) : QJsonArray{});
                    finish();
                });
            }
            finish();
        });
    }

    return false; // drag is deferred until the fetches above finish
}

void SubsonicBrowser::cancelDragFetch()
{
    ++m_dragFetchToken;
    m_dragFetching = false;
}

TrackList SubsonicBrowser::tracksForDrag(const QList<QTreeWidgetItem*>& items)
{
    const SubsonicSettings settings = loadSubsonicSettings(m_settings);
    if(!settings.isValid()) {
        return {};
    }
    m_client->setSettings(settings);

    QList<QJsonObject> songs;
    QSet<QString> seenIds;
    const auto appendSong = [&](const QJsonObject& song) {
        const QString id = song.value(u"id"_s).toString();
        if(id.isEmpty() || !seenIds.contains(id)) {
            seenIds.insert(id);
            songs.push_back(song);
        }
    };
    const auto appendSongs = [&](const QJsonArray& array) {
        for(const QJsonValue& value : array) {
            appendSong(value.toObject());
        }
    };

    // Read from the load caches rather than the tree children: on a first drag the children may still
    // be placeholders (the fetch is async), which is why dragging an unexpanded item used to fail.
    std::function<void(const QList<QTreeWidgetItem*>&)> collect = [&](const QList<QTreeWidgetItem*>& list) {
        for(QTreeWidgetItem* item : list) {
            if(!item) {
                continue;
            }
            const QString id = item->data(0, IdRole).toString();
            const int kind   = item->data(0, KindRole).toInt();
            if(kind == Song) {
                appendSong(item->data(0, JsonRole).toJsonObject());
            } else if(kind == Album) {
                if(const auto cached = m_songsByAlbum.constFind(id); cached != m_songsByAlbum.constEnd()) {
                    appendSongs(cached.value());
                } else {
                    ensureChildrenLoaded(item, false);
                }
            } else if(kind == PlaylistNode) {
                if(const auto cached = m_playlistEntries.constFind(id); cached != m_playlistEntries.constEnd()) {
                    appendSongs(cached.value());
                } else {
                    ensureChildrenLoaded(item, false);
                }
            } else if(kind == Artist) {
                for(const QJsonValue& album : m_albumsByArtist.value(id)) {
                    appendSongs(m_songsByAlbum.value(album.toObject().value(u"id"_s).toString()));
                }
                if(!m_albumsByArtist.contains(id)) {
                    ensureChildrenLoaded(item, false);
                }
            } else if(kind == ResultHeader) {
                QList<QTreeWidgetItem*> children;
                for(int i{0}; i < item->childCount(); ++i) {
                    children.push_back(item->child(i));
                }
                collect(children);
            }
        }
    };
    collect(items);

    if(songs.empty()) {
        return {};
    }

    TrackList tracks;
    tracks.reserve(songs.size());
    for(const QJsonObject& song : songs) {
        const QString songId = song.value(u"id"_s).toString();
        const QString local  = m_libraryDownloads ? m_libraryDownloads->existingLocalPath(song) : QString{};
        tracks.push_back(trackForSong(song, local.isEmpty() ? streamTrackPath(songId) : local));
    }
    qCInfo(SUBSONIC) << "Dragging" << tracks.size() << "track(s)";
    return tracks;
}

void SubsonicBrowser::loadChildren(QTreeWidgetItem* item, int kind, const QString& id, std::function<void()> onDone,
                                   bool expand)
{
    if(onDone) {
        m_pendingLoads[item].push_back(std::move(onDone));
    }

    // A fetch for this item is already in flight: the callback registered above will run when it finishes.
    if(m_loading.contains(item)) {
        return;
    }
    m_loading.insert(item);

    const int treeGeneration = m_treeGeneration;
    auto callback = [this, item, kind, treeGeneration, expand](const QJsonObject& object, const QString& error) {
        if(treeGeneration != m_treeGeneration) {
            return;
        }
        m_loading.erase(item);

        if(error.isEmpty()) {
            populateChildren(item, kind, object, expand);
        }
        else {
            while(item->childCount() > 0) {
                delete item->takeChild(0);
            }
            item->setData(0, LoadedRole, false);
            setStatus(error);
        }

        if(const auto pending = m_pendingLoads.find(item); pending != m_pendingLoads.end()) {
            auto callbacks = std::move(pending->second);
            m_pendingLoads.erase(pending);
            for(const auto& callbackFn : callbacks) {
                if(callbackFn) {
                    callbackFn();
                }
            }
        }
    };

    if(kind == Artist) {
        if(const auto cached = m_albumsByArtist.constFind(id); cached != m_albumsByArtist.constEnd()) {
            QJsonObject object;
            object[u"album"_s] = cached.value();
            callback(object, {});
            return;
        }
        m_client->getArtist(id, callback);
    }
    else if(kind == PlaylistNode) {
        if(const auto cached = m_playlistEntries.constFind(id); cached != m_playlistEntries.constEnd()) {
            QJsonObject object;
            object[u"entry"_s] = cached.value();
            callback(object, {});
            return;
        }
        m_client->getPlaylist(id, callback);
    }
    else {
        if(const auto cached = m_songsByAlbum.constFind(id); cached != m_songsByAlbum.constEnd()) {
            QJsonObject object;
            object[u"song"_s] = cached.value();
            callback(object, {});
            return;
        }
        m_client->getAlbum(id, callback);
    }
}

void SubsonicBrowser::populateChildren(QTreeWidgetItem* item, int kind, const QJsonObject& object, bool expand)
{
    while(item->childCount() > 0) {
        delete item->takeChild(0);
    }

    item->setData(0, LoadedRole, true);

    if(kind == Artist) {
        const QJsonArray albums = asArray(object.value(u"album"_s));
        m_albumsByArtist.insert(item->data(0, IdRole).toString(), albums);
        for(const QJsonObject& album : sortedAlbums(albums, m_albumSort)) {
            addPlaceholder(createAlbumItem(item, album));
        }
    }
    else if(kind == Album) {
        const QJsonArray songs = asArray(object.value(u"song"_s));
        m_songsByAlbum.insert(item->data(0, IdRole).toString(), songs);
        const QBrush muted = m_tree->palette().brush(QPalette::PlaceholderText);
        for(const QJsonValue& value : songs) {
            const QJsonObject song = value.toObject();
            auto* track = createSongItem(item, song);
            if(m_filterMode && !m_searchSongMatches.value(song.value(u"id"_s).toString())) {
                for(int column = 0; column < m_tree->columnCount(); ++column) {
                    track->setForeground(column, muted);
                }
            }
        }
    }
    else if(kind == PlaylistNode) {
        const QJsonArray entries = asArray(object.value(u"entry"_s));
        m_playlistEntries.insert(item->data(0, IdRole).toString(), entries);
        for(const QJsonValue& value : entries) {
            createSongItem(item, value.toObject());
        }
        // Gonic (and possibly others) silently drop playlist items whose paths no longer resolve,
        // returning an empty entry list. Surface that instead of expanding to nothing.
        if(entries.isEmpty()) {
            addPlaceholder(item, tr("No tracks (server returned none)"));
        }
    }

    if(expand) {
        item->setExpanded(true);
    }

    restoreExpansion(item);
    if(kind == Album && item->isExpanded()) {
        searchMoreAlbumSongs();
    }
}

QTreeWidgetItem* SubsonicBrowser::createArtistItem(const QJsonObject& artist, QTreeWidgetItem* parent)
{
    auto* item = parent ? new QTreeWidgetItem{parent} : new QTreeWidgetItem{m_tree};
    item->setText(0, artist.value(u"name"_s).toString());
    item->setData(0, KindRole, Artist);
    item->setData(0, IdRole, artist.value(u"id"_s).toString());
    return item;
}

QTreeWidgetItem* SubsonicBrowser::createAlbumItem(QTreeWidgetItem* parent, const QJsonObject& album)
{
    auto* child = new QTreeWidgetItem{parent};
    child->setText(0, album.value(u"name"_s).toString());
    child->setText(1, album.value(u"artist"_s).toString());
    child->setText(2, QString::number(album.value(u"year"_s).toInt()));
    child->setData(0, KindRole, Album);
    child->setData(0, IdRole, album.value(u"id"_s).toString());
    applyCover(child, album.value(u"coverArt"_s).toString());
    return child;
}

QTreeWidgetItem* SubsonicBrowser::createSongItem(QTreeWidgetItem* parent, const QJsonObject& song)
{
    auto* child = new QTreeWidgetItem{parent};

    const int trackNumber = song.value(u"track"_s).toInt();
    const QString title   = song.value(u"title"_s).toString();
    child->setText(0, trackNumber > 0 ? u"%1. %2"_s.arg(trackNumber, 2, 10, QLatin1Char{'0'}).arg(title)
                                      : title);
    child->setText(1, song.value(u"artist"_s).toString());
    child->setText(2, song.value(u"album"_s).toString());
    child->setToolTip(0, tr("%1\n%2 — %3").arg(title, child->text(1), child->text(2)));

    const int seconds = song.value(u"duration"_s).toInt();
    if(seconds > 0) {
        child->setText(3, u"%1:%2"_s.arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char{'0'}));
    }

    const qint64 size = songSize(song);
    if(size > 0) {
        child->setText(4, QLocale{}.formattedDataSize(size));
    }

    child->setData(0, KindRole, Song);
    child->setData(0, IdRole, song.value(u"id"_s).toString());
    child->setData(0, JsonRole, song);
    applyCover(child, song.value(u"coverArt"_s).toString());

    child->setText(5, downloadedText(song));
    return child;
}

void SubsonicBrowser::addPlaceholder(QTreeWidgetItem* item, const QString& text)
{
    auto* placeholder = new QTreeWidgetItem{item};
    placeholder->setText(0, text.isEmpty() ? tr("Loading...") : text);
    placeholder->setData(0, KindRole, Placeholder);
    placeholder->setDisabled(true);
}

void SubsonicBrowser::gatherTracks(const QList<QTreeWidgetItem*>& items, const std::shared_ptr<GatherState>& state)
{
    for(QTreeWidgetItem* item : items) {
        if(!item) {
            continue;
        }

        const int kind = item->data(0, KindRole).toInt();
        if(kind == Song) {
            const QJsonObject song = item->data(0, JsonRole).toJsonObject();
            state->bytes += songSize(song);
            state->songs.push_back(song);
        } else if(kind == ResultHeader) {
            QList<QTreeWidgetItem*> children;
            for(int i{0}; i < item->childCount(); ++i) {
                children.push_back(item->child(i));
            }
            gatherTracks(children, state);
        } else if(kind == Artist || kind == Album || kind == PlaylistNode) {
            if(item->data(0, LoadedRole).toBool()) {
                QList<QTreeWidgetItem*> children;
                for(int i{0}; i < item->childCount(); ++i) {
                    children.push_back(item->child(i));
                }
                gatherTracks(children, state);
            } else {
                ++state->pending;
                const int generation = m_generation;
                loadChildren(item, kind, item->data(0, IdRole).toString(), [this, item, state, generation] {
                    if(generation == m_generation) {
                        QList<QTreeWidgetItem*> children;
                        for(int i{0}; i < item->childCount(); ++i) {
                            children.push_back(item->child(i));
                        }
                        gatherTracks(children, state);
                    }
                    --state->pending;
                    finishGather(state);
                });
            }
        }
    }

    finishGather(state);
}

void SubsonicBrowser::finishGather(const std::shared_ptr<GatherState>& state)
{
    if(state->finished || state->pending > 0) {
        return;
    }
    state->finished = true;

    if(state->songs.empty()) {
        setStatus(tr("No tracks to add."));
        return;
    }

    if(state->action == BrowserAction::Download) {
        downloadToLibrary(state);
        return;
    }

    const SubsonicSettings settings = loadSubsonicSettings(m_settings);
    m_client->setSettings(settings);

    qCInfo(SUBSONIC) << "Adding" << state->songs.size() << "track(s), total"
                     << QLocale{}.formattedDataSize(state->bytes);

    TrackList tracks;
    tracks.reserve(state->songs.size());
    for(const QJsonObject& song : state->songs) {
        const QString songId = song.value(u"id"_s).toString();
        const QString local  = m_libraryDownloads ? m_libraryDownloads->existingLocalPath(song) : QString{};
        tracks.push_back(trackForSong(song, local.isEmpty() ? streamTrackPath(songId) : local));
    }
    applyAction(tracks, state->action, true);
}

void SubsonicBrowser::downloadToLibrary(const std::shared_ptr<GatherState>& state)
{
    if(!m_libraryDownloads) {
        setStatus(tr("Library downloads are unavailable."));
        return;
    }

    qCInfo(SUBSONIC) << "Queuing" << state->songs.size() << "track(s) for library download";
    m_libraryDownloads->enqueue(state->songs);
    setStatus(tr("Queued %1 track(s) for download.").arg(state->songs.size()));
}

void SubsonicBrowser::applyAction(const TrackList& tracks, BrowserAction action, bool startPlayback)
{
    if(tracks.empty()) {
        setStatus(tr("No tracks to add."));
        return;
    }

    qCInfo(SUBSONIC) << "Action" << static_cast<int>(action) << tracks.size() << "track(s), first="
                     << tracks.front().filepath() << "remote=" << tracks.front().isRemote();

    switch(action) {
        case BrowserAction::Play:
            m_interactor->tracksToCurrentPlaylistReplace(tracks, startPlayback);
            setStatus(tr("Playing %1 track(s).").arg(tracks.size()));
            break;
        case BrowserAction::AddToPlaylist:
            m_interactor->tracksToCurrentPlaylist(tracks);
            setStatus(tr("Added %1 track(s).").arg(tracks.size()));
            break;
        case BrowserAction::PlayNext:
            if(auto* player = m_interactor->playerController()) {
                player->queueTracksNext(tracks);
            }
            setStatus(tr("Queued %1 track(s) to play next.").arg(tracks.size()));
            break;
        case BrowserAction::AddToQueue:
            if(auto* player = m_interactor->playerController()) {
                player->queueTracks(tracks);
            }
            setStatus(tr("Queued %1 track(s).").arg(tracks.size()));
            break;
        default:
            break; // Download is handled in finishGather() before tracks are built
    }
}

void SubsonicBrowser::showContextMenu(const QPoint& pos)
{
    QTreeWidgetItem* item = m_tree->itemAt(pos);
    if(!item) {
        return;
    }
    const QPersistentModelIndex index{m_tree->indexFromItem(item)};

    if(!item->isSelected()) {
        m_tree->clearSelection();
        item->setSelected(true);
    }

    QMenu menu{this};
    QAction* playAction  = menu.addAction(tr("Play"));
    QAction* addAction   = menu.addAction(tr("Add to Playlist"));
    menu.addSeparator();
    QAction* nextAction  = menu.addAction(tr("Play Next"));
    QAction* queueAction = menu.addAction(tr("Add to Queue"));
    menu.addSeparator();
    QAction* downloadAction = menu.addAction(tr("Download to Library"));
    QAction* starAction{nullptr};
    QAction* unstarAction{nullptr};
    QAction* removeFromPlaylistAction{nullptr};
    if(item->data(0, KindRole).toInt() == Song) {
        menu.addSeparator();
        starAction   = menu.addAction(tr("Star"));
        unstarAction = menu.addAction(tr("Unstar"));
        // Only a song shown directly under a server playlist can be removed from it.
        if(auto* parent = item->parent();
           parent && parent->data(0, KindRole).toInt() == PlaylistNode) {
            removeFromPlaylistAction = menu.addAction(tr("Remove from Server Playlist"));
        }
    }

    QStringList songIds;
    for(QTreeWidgetItem* selected : m_tree->selectedItems()) {
        if(selected->data(0, KindRole).toInt() == Song) {
            songIds.push_back(selected->data(0, IdRole).toString());
        }
    }

    QHash<QAction*, QString> playlistActions;
    QAction* newServerPlaylistAction{nullptr};
    if(!songIds.isEmpty()) {
        menu.addSeparator();
        QMenu* addToServer = menu.addMenu(tr("Add to Server Playlist"));
        for(const QJsonObject& playlist : m_playlists) {
            playlistActions.insert(addToServer->addAction(playlist.value(u"name"_s).toString()),
                                   playlist.value(u"id"_s).toString());
        }
        addToServer->addSeparator();
        newServerPlaylistAction = addToServer->addAction(tr("New Playlist..."));
    }

    QAction* renamePlaylistAction{nullptr};
    QAction* deletePlaylistAction{nullptr};
    if(item->data(0, KindRole).toInt() == PlaylistNode) {
        menu.addSeparator();
        renamePlaylistAction = menu.addAction(tr("Rename Playlist..."));
        deletePlaylistAction = menu.addAction(tr("Delete Playlist..."));
    }

    QAction* cancelAction{nullptr};
    if(m_libraryDownloads && m_libraryDownloads->isActive()) {
        cancelAction = menu.addAction(tr("Cancel Download"));
    }

    QAction* chosen = menu.exec(m_tree->viewport()->mapToGlobal(pos));
    if(!chosen || !index.isValid()) {
        return;
    }

    if(chosen == playAction) {
        playSelection(BrowserAction::Play);
    }
    else if(chosen == addAction) {
        playSelection(BrowserAction::AddToPlaylist);
    }
    else if(chosen == nextAction) {
        playSelection(BrowserAction::PlayNext);
    }
    else if(chosen == queueAction) {
        playSelection(BrowserAction::AddToQueue);
    }
    else if(chosen == starAction || chosen == unstarAction) {
        const bool star = chosen == starAction;
        m_client->setSettings(loadSubsonicSettings(m_settings));
        QStringList ids;
        for(QTreeWidgetItem* selected : m_tree->selectedItems()) {
            if(selected->data(0, KindRole).toInt() == Song) {
                ids.push_back(selected->data(0, IdRole).toString());
            }
        }
        if(ids.isEmpty()) {
            ids.push_back(item->data(0, IdRole).toString());
        }
        for(const QString& id : ids) {
            if(!id.isEmpty()) {
                m_client->star(id, star);
            }
        }
        setStatus(star ? tr("Starred %n song(s).", nullptr, static_cast<int>(ids.size()))
                       : tr("Unstarred %n song(s).", nullptr, static_cast<int>(ids.size())));
    }
    else if(playlistActions.contains(chosen)) {
        addSongsToServerPlaylist(playlistActions.value(chosen), songIds);
    }
    else if(newServerPlaylistAction && chosen == newServerPlaylistAction) {
        createServerPlaylist(songIds);
    }
    else if(renamePlaylistAction && chosen == renamePlaylistAction) {
        renameSelectedPlaylist(item);
    }
    else if(deletePlaylistAction && chosen == deletePlaylistAction) {
        deleteSelectedPlaylist(item);
    }
    else if(removeFromPlaylistAction && chosen == removeFromPlaylistAction) {
        removeSongsFromPlaylist(item);
    }
    else if(chosen == downloadAction) {
        playSelection(BrowserAction::Download);
    }
    else if(cancelAction && chosen == cancelAction) {
        m_libraryDownloads->cancel();
        setStatus(tr("Download cancelled."));
    }
}

void SubsonicBrowser::discoverSongs(bool starred)
{
    const SubsonicSettings settings = loadSubsonicSettings(m_settings);
    if(!settings.isValid()) {
        setStatus(tr("Configure the server first."));
        return;
    }
    m_client->setSettings(settings);

    const int generation = m_treeGeneration;
    const auto show = [this, generation, starred](const QJsonArray& items, const QString& error) {
        if(generation != m_treeGeneration) {
            return;
        }
        if(!error.isEmpty()) {
            setStatus(error);
            return;
        }
        showDiscoverySongs(starred ? tr("Starred") : tr("Random"), items);
    };

    if(starred) {
        setStatus(tr("Loading starred songs…"));
        m_client->getStarred(show);
    }
    else {
        setStatus(tr("Loading random songs…"));
        m_client->getRandomSongs(show);
    }
}

void SubsonicBrowser::showServerAlbumList(const QString& type, int offset)
{
    setStatus(offset > 0 ? tr("Loading more albums...") : tr("Loading %1...").arg(m_albumListTitle.toLower()));
    m_albumListLoading = true;

    const int generation = m_generation;
    m_client->getAlbumList2(
        type,
        [this, generation, type, offset](const QJsonArray& items, const QString& error) {
            m_albumListLoading = false;
            // Ignore a late reply if the user switched back to a per-artist sort meanwhile.
            if(generation != m_generation || serverAlbumType(m_albumSort) != type) {
                return;
            }
            if(!error.isEmpty()) {
                setStatus(error);
                return;
            }

            if(offset == 0) {
                clearTree();
                addPlaylistsHeader(); // playlists stay pinned at the top
                m_albumListHeader = createResultHeader(QString{});
                m_tree->addTopLevelItem(m_albumListHeader);
                m_albumListHeader->setExpanded(true);
            }
            else if(!m_albumListHeader) {
                return; // the listing was cleared while this page was in flight
            }

            // Keep the viewport where the user left it when appending another page.
            const int scroll = m_tree->verticalScrollBar()->value();

            // Drop the old "Load more" row; a fresh one is appended below if there is more.
            delete m_albumListMore;
            m_albumListMore = nullptr;

            for(const QJsonObject& album : sortedAlbums(items, AlbumSort::ServerOrder)) {
                addPlaceholder(createAlbumItem(m_albumListHeader, album));
            }
            m_albumListLoaded += static_cast<int>(items.size());

            if(items.size() >= AlbumPageSize) {
                m_albumListMore = new QTreeWidgetItem{m_albumListHeader};
                m_albumListMore->setText(0, tr("Load more..."));
                m_albumListMore->setData(0, KindRole, LoadMore);
            }

            m_albumListHeader->setText(0, tr("%1 (%2%3)")
                                              .arg(m_albumListTitle)
                                              .arg(m_albumListLoaded)
                                              .arg(m_albumListMore ? u"+"_s : u""_s));
            if(offset > 0) {
                // Only the rows below the viewport changed, so restore the scroll offset instead of
                // jumping to the new "Load more" row.
                m_tree->verticalScrollBar()->setValue(scroll);
            }
            else {
                m_tree->scrollToItem(m_albumListHeader);
            }
            setStatus(m_albumListLoaded == 0
                          ? tr("%1: no albums (the server may not support this list).").arg(m_albumListTitle)
                          : tr("%1: %2 album(s)").arg(m_albumListTitle).arg(m_albumListLoaded));
        },
        AlbumPageSize, offset);
}

void SubsonicBrowser::showDiscoverySongs(const QString& title, const QJsonArray& songs)
{
    if(songs.isEmpty()) {
        setStatus(tr("%1: no songs.").arg(title));
        return;
    }

    delete m_discoveryHeader;
    auto* header = createResultHeader(tr("%1 (%2)").arg(title).arg(songs.size()));
    m_discoveryHeader = header;
    m_tree->insertTopLevelItem(0, header);
    for(const QJsonValue& song : songs) {
        createSongItem(header, song.toObject());
    }
    header->setExpanded(true);
    m_tree->scrollToItem(header);
    setStatus(tr("%1: %2 song(s)").arg(title).arg(songs.size()));
}

void SubsonicBrowser::createServerPlaylist(const QStringList& songIds)
{
    bool accepted{false};
    const QString name = QInputDialog::getText(this, tr("New playlist"), tr("Playlist name:"), QLineEdit::Normal,
                                               {}, &accepted);
    if(!accepted || name.trimmed().isEmpty()) {
        return;
    }

    m_client->setSettings(loadSubsonicSettings(m_settings));
    m_client->createPlaylist(name.trimmed(), songIds, [this](bool ok, const QString& error) {
        setStatus(ok ? tr("Playlist created.") : error);
        if(ok) {
            refresh();
        }
    });
}

void SubsonicBrowser::addSongsToServerPlaylist(const QString& id, const QStringList& songIds)
{
    if(id.isEmpty() || songIds.isEmpty()) {
        return;
    }
    m_client->setSettings(loadSubsonicSettings(m_settings));
    m_client->addToPlaylist(id, songIds, [this](bool ok, const QString& error) {
        setStatus(ok ? tr("Added to playlist.") : error);
        if(ok) {
            refresh();
        }
    });
}

void SubsonicBrowser::renameSelectedPlaylist(QTreeWidgetItem* item)
{
    const QString id = item->data(0, IdRole).toString();
    bool accepted{false};
    const QString name = QInputDialog::getText(this, tr("Rename playlist"), tr("Playlist name:"), QLineEdit::Normal,
                                               item->text(0), &accepted);
    if(!accepted || name.trimmed().isEmpty()) {
        return;
    }

    m_client->setSettings(loadSubsonicSettings(m_settings));
    m_client->renamePlaylist(id, name.trimmed(), [this](bool ok, const QString& error) {
        setStatus(ok ? tr("Playlist renamed.") : error);
        if(ok) {
            refresh();
        }
    });
}

void SubsonicBrowser::deleteSelectedPlaylist(QTreeWidgetItem* item)
{
    const QString id = item->data(0, IdRole).toString();
    if(id.isEmpty()) {
        return;
    }
    const auto answer = QMessageBox::question(this, tr("Foonic"),
                                              tr("Delete playlist \"%1\" from the server?").arg(item->text(0)),
                                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if(answer != QMessageBox::Yes) {
        return;
    }

    m_client->setSettings(loadSubsonicSettings(m_settings));
    m_client->deletePlaylist(id, [this](bool ok, const QString& error) {
        setStatus(ok ? tr("Playlist deleted.") : error);
        if(ok) {
            refresh();
        }
    });
}

void SubsonicBrowser::removeSongsFromPlaylist(QTreeWidgetItem* item)
{
    auto* playlist = item ? item->parent() : nullptr;
    if(!playlist || playlist->data(0, KindRole).toInt() != PlaylistNode) {
        return;
    }
    const QPersistentModelIndex playlistIndex{m_tree->indexFromItem(playlist)};
    const QString playlistId = playlist->data(0, IdRole).toString();

    QList<int> indexes;
    for(QTreeWidgetItem* selected : m_tree->selectedItems()) {
        if(selected->parent() == playlist) {
            indexes.push_back(playlist->indexOfChild(selected));
        }
    }
    if(indexes.isEmpty()) {
        indexes.push_back(playlist->indexOfChild(item));
    }

    const auto answer = QMessageBox::question(
        this, tr("Foonic"),
        tr("Remove %n song(s) from playlist \"%1\"?", "", indexes.size()).arg(playlist->text(0)),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if(answer != QMessageBox::Yes || !playlistIndex.isValid()) {
        return;
    }

    m_client->setSettings(loadSubsonicSettings(m_settings));
    m_client->removeFromPlaylist(playlistId, indexes,
                                 [this](bool ok, const QString& error) {
                                     setStatus(ok ? tr("Removed from playlist.") : error);
                                     if(ok) {
                                         refresh();
                                     }
                                 });
}

void SubsonicBrowser::showHeaderMenu(const QPoint& pos)
{
    auto* header = static_cast<AutoHeaderView*>(m_tree->header());
    const QPoint global = header->viewport()->mapToGlobal(pos);
    QMenu menu{this};
    header->addHeaderContextMenu(&menu, global);
    auto* showAll = menu.addAction(tr("Show all columns"));
    showAll->setEnabled(header->hiddenSectionCount() > 0);
    connect(showAll, &QAction::triggered, header, [header] {
        for(int column = 0; column < header->count(); ++column) {
            if(header->isSectionHidden(column)) {
                header->showHeaderSection(column);
            }
        }
        Q_EMIT header->layoutEdited();
    });
    menu.exec(global);
}

void SubsonicBrowser::playSelection(BrowserAction action)
{
    const QList<QTreeWidgetItem*> selected = m_tree->selectedItems();
    if(selected.empty()) {
        setStatus(tr("Select an artist, album or song first."));
        return;
    }

    auto state    = std::make_shared<GatherState>();
    state->action = action;
    gatherTracks(selected, state);
}

Track SubsonicBrowser::trackForSong(const QJsonObject& song, const QString& filepath) const
{
    Track track = trackFromSong(song, filepath);
    const QString coverArt = song.value(u"coverArt"_s).toString();
    if(!coverArt.isEmpty() && filepath.startsWith(u"foonic://"_s)) {
        track.replaceExtraTag(QLatin1StringView{CoverIdTag}, coverArt);
    }
    return track;
}

QString SubsonicBrowser::coverCachePath(const QString& coverArtId) const
{
    const auto key = QCryptographicHash::hash(coverArtId.toUtf8(), QCryptographicHash::Sha256).toHex();
    return m_coverDirectory + u'/' + QString::fromLatin1(key);
}

QString SubsonicBrowser::downloadedText(const QJsonObject& song) const
{
    // Cached: the probe hits the filesystem, and this runs for every song row that gets built.
    const QString id = song.value(u"id"_s).toString();
    if(const auto cached = m_downloadedCache.constFind(id); cached != m_downloadedCache.constEnd()) {
        return cached.value();
    }

    const bool downloaded = m_libraryDownloads && !m_libraryDownloads->existingLocalPath(song).isEmpty();
    const QString text   = downloaded ? u"\u2713 Downloaded"_s : QString{};
    m_downloadedCache.insert(id, text);
    return text;
}

QString SubsonicBrowser::albumSortLabel(AlbumSort mode) const
{
    switch(mode) {
        case AlbumSort::Newest:
            return tr("Recently added");
        case AlbumSort::Recent:
            return tr("Recently played");
        case AlbumSort::Frequent:
            return tr("Most played");
        case AlbumSort::Highest:
            return tr("Top rated");
        case AlbumSort::Starred:
            return tr("Favourite");
        default:
            return {};
    }
}

void SubsonicBrowser::clearFilter()
{
    m_filter->clear();
    m_filterTimer->stop();
    m_matchMode = MatchMode::Contains;

    // Signals are blocked: the flags are set here, and one applyFilter() covers the rest.
    for(const auto& [action, flag] : std::as_const(m_scopeActions)) {
        const QSignalBlocker blocker{action};
        action->setChecked(true);
        *flag = true;
    }
    for(QAction* action : std::as_const(m_matchActions)) {
        const QSignalBlocker blocker{action};
        action->setChecked(action->data().toInt() == static_cast<int>(MatchMode::Contains));
    }

    applyFilter();
}

void SubsonicBrowser::updateDownloadedColumn()
{
    // ponytail: linear scan on every finished download; track just that row if the tree grows huge.
    QTreeWidgetItemIterator it{m_tree};
    while(*it) {
        QTreeWidgetItem* item = *it;
        if(item->data(0, KindRole).toInt() == Song) {
            const QString text = downloadedText(item->data(0, JsonRole).toJsonObject());
            if(item->text(5) != text) {
                item->setText(5, text);
            }
        }
        ++it;
    }
}

void SubsonicBrowser::applyCover(QTreeWidgetItem* item, const QString& coverArtId)
{
    if(coverArtId.isEmpty()) {
        return;
    }

    const QString path = coverCachePath(coverArtId);
    QPixmap pixmap;
    if(QPixmapCache::find(path, &pixmap)) {
        item->setIcon(0, QIcon{pixmap});
        return;
    }
    if(pixmap.load(path)) {
        QPixmapCache::insert(path, pixmap);
        item->setIcon(0, QIcon{pixmap});
        return;
    }

    auto& rows = m_coverRequests[path];
    rows.append(m_tree->indexFromItem(item));
    if(rows.size() > 1) {
        return; // already in flight or queued for this cover
    }

    if(m_activeCoverRequests < MaxCoverRequests) {
        startCoverRequest(coverArtId);
    }
    else {
        m_pendingCoverIds.push_back(coverArtId);
    }
}

void SubsonicBrowser::startCoverRequest(const QString& coverArtId)
{
    const QString path = coverCachePath(coverArtId);
    ++m_activeCoverRequests;

    auto* reply = m_client->getCoverArt(coverArtId, ThumbnailSize);
    connect(reply, &QNetworkReply::finished, this, [this, reply, path] {
        --m_activeCoverRequests;
        const auto rows = m_coverRequests.take(path);

        if(reply->error() == QNetworkReply::NoError) {
            QByteArray data = reply->readAll();
            QBuffer buffer{&data};
            buffer.open(QIODevice::ReadOnly);
            QImageReader reader{&buffer};
            const QSize size = reader.size();
            const bool oversized = size.width() > ThumbnailSize || size.height() > ThumbnailSize;
            if(oversized) {
                reader.setScaledSize(size.scaled(ThumbnailSize, ThumbnailSize, Qt::KeepAspectRatio));
            }
            QPixmap image = QPixmap::fromImage(reader.read());
            if(!image.isNull()) {
                // Some image formats ignore the scaled-size hint; bound the thumbnail either way.
                const bool tooBig = image.width() > ThumbnailSize || image.height() > ThumbnailSize;
                if(tooBig) {
                    image = image.scaled(ThumbnailSize, ThumbnailSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                }

                QSaveFile file{path};
                if(file.open(QIODevice::WriteOnly)
                   && ((oversized || tooBig) ? image.save(&file, "PNG") : file.write(data) == data.size())) {
                    file.commit();
                }
                QPixmapCache::insert(path, image);
                const QIcon icon{image};
                for(const auto& row : rows) {
                    if(row.isValid()) {
                        m_tree->itemFromIndex(row)->setIcon(0, icon);
                    }
                }
            }
        }

        while(m_activeCoverRequests < MaxCoverRequests && !m_pendingCoverIds.isEmpty()) {
            startCoverRequest(m_pendingCoverIds.takeFirst());
        }
    });
}

void SubsonicBrowser::applyFilter()
{
    if(m_applyingFilter) {
        return;
    }

    m_applyingFilter = true;
    m_filterTimer->stop();
    m_searchSongMatches.clear();
    m_searchSongOffset = 0;

    if(m_filterText.isEmpty()) {
        ++m_searchGeneration; // drop any in-flight search results
        ++m_playlistScanToken;
        m_playlistScanQueue.clear();
        if(m_filterMode) {
            m_filterMode = false;
            rebuildArtistTree();
        }
    }
    else {
        m_filterMode         = true;
        const int generation = ++m_searchGeneration;
        m_searchResultReady  = false;
        setStatus(tr("Searching..."));

        const QString query = serverQueryFor(parseFilter(m_filterText, m_matchMode));
        if(m_searchPlaylists) {
            startPlaylistScan();
        }

        if(query.isEmpty()) {
            // Only exclusions / nothing searchable server-side: render from local data only.
            m_searchResult      = {};
            m_searchResultReady = true;
            renderSearchView();
        }
        else {
            m_client->search(query, m_searchArtists ? 30 : 0, m_searchAlbums ? 30 : 0,
                             m_searchSongs ? SearchSongPageSize : 0,
                             [this, generation](const QJsonObject& result, const QString& error) {
                                 if(generation != m_searchGeneration || m_filterTimer->isActive()) {
                                     return;
                                 }
                                 if(!error.isEmpty()) {
                                     setStatus(error);
                                     return;
                                 }
                                 m_searchResult      = result;
                                 m_searchResultReady = true;
                                 if(m_searchSongs) {
                                     rememberSearchSongPage(asArray(result.value(u"song"_s)), 0);
                                 }
                                 renderSearchView();
                             });
        }
    }

    m_applyingFilter = false;
}

void SubsonicBrowser::clearTree()
{
    // Invalidate any in-flight lazy loads so their callbacks don't touch deleted items.
    ++m_treeGeneration;
    m_pendingLoads.clear();
    m_loading.clear();
    m_albumListHeader = nullptr;
    m_albumListMore   = nullptr;
    m_albumListLoaded = 0;
    m_playlistsHeader = nullptr;
    m_discoveryHeader = nullptr;
    m_tree->clear();
}

void SubsonicBrowser::rebuildArtistTree()
{
    if(const QString type = serverAlbumType(m_albumSort); !type.isEmpty()) {
        showServerAlbumList(type);
        return;
    }

    clearTree();
    // Playlists always stay pinned at the top, above the (sortable) artist list.
    addPlaylistsHeader();

    QList<QJsonObject> artists = m_artists;
    sortArtists(artists, m_artistSort);
    for(const QJsonObject& artist : artists) {
        auto* item = createArtistItem(artist);
        addPlaceholder(item);
    }
    restoreExpansion(nullptr);
    setStatus(tr("%1 artists").arg(m_artists.size()));
}

QTreeWidgetItem* SubsonicBrowser::createResultHeader(const QString& title)
{
    auto* header = new QTreeWidgetItem;
    header->setText(0, title);
    header->setData(0, KindRole, ResultHeader);
    header->setFirstColumnSpanned(true);
    QFont font = header->font(0);
    font.setBold(true);
    header->setFont(0, font);
    header->setExpanded(true);
    return header;
}

QTreeWidgetItem* SubsonicBrowser::createPlaylistItem(QTreeWidgetItem* parent, const QJsonObject& playlist)
{
    auto* item = new QTreeWidgetItem{parent};
    item->setText(0, playlist.value(u"name"_s).toString());
    item->setText(1, playlist.value(u"owner"_s).toString());
    item->setText(2, tr("%1 songs").arg(playlist.value(u"songCount"_s).toInt()));
    item->setData(0, KindRole, PlaylistNode);
    item->setData(0, IdRole, playlist.value(u"id"_s).toString());
    applyCover(item, playlist.value(u"coverArt"_s).toString());
    addPlaceholder(item);
    return item;
}

void SubsonicBrowser::addPlaylistsHeader()
{
    // Playlists and artists load in parallel: never add a second header if the other one won.
    if(m_playlists.isEmpty() || m_playlistsHeader) {
        return;
    }

    m_playlistsHeader = createResultHeader(tr("Playlists (%1)").arg(m_playlists.size()));
    m_tree->insertTopLevelItem(0, m_playlistsHeader);
    QList<QJsonObject> playlists = m_playlists;
    sortPlaylists(playlists, m_playlistSort);
    for(const QJsonObject& playlist : playlists) {
        createPlaylistItem(m_playlistsHeader, playlist);
    }
    restoreExpansion(m_playlistsHeader);
}

void SubsonicBrowser::startPlaylistScan()
{
    ++m_playlistScanToken; // cancel any in-flight scan; its callbacks will be ignored
    m_playlistScanQueue.clear();
    m_playlistScanDone = 0;
    for(const QJsonObject& playlist : m_playlists) {
        const QString id = playlist.value(u"id"_s).toString();
        if(!m_playlistEntries.contains(id)) {
            m_playlistScanQueue.push_back(id);
        }
    }
    m_playlistScanTotal = m_playlistScanQueue.size();
    pumpPlaylistScan();
}

void SubsonicBrowser::pumpPlaylistScan()
{
    while(m_playlistScanActive < MaxPlaylistFetches && !m_playlistScanQueue.isEmpty()) {
        const int token  = m_playlistScanToken;
        const QString id = m_playlistScanQueue.takeFirst();
        ++m_playlistScanActive;
        m_client->getPlaylist(id, [this, token, id](const QJsonObject& object, const QString& error) {
            --m_playlistScanActive;
            if(token == m_playlistScanToken) {
                m_playlistEntries.insert(id, error.isEmpty() ? asArray(object.value(u"entry"_s)) : QJsonArray{});
                ++m_playlistScanDone;
                if(m_filterMode) {
                    setStatus(tr("Searching playlists (%1/%2)...").arg(m_playlistScanDone).arg(m_playlistScanTotal));
                }
            }
            pumpPlaylistScan();
        });
    }

    if(m_playlistScanActive == 0 && m_playlistScanQueue.isEmpty()) {
        renderSearchView(); // scan finished: show any track matches
    }
}

void SubsonicBrowser::renderSearchView()
{
    if(m_searchResultReady && m_filterMode) {
        buildSearchTree(m_searchResult);
    }
}

void SubsonicBrowser::rememberSearchSongPage(const QJsonArray& songs, int offset)
{
    const auto terms = parseFilter(m_filterText, m_matchMode);
    const bool precise = needsLocalMatching(terms, m_matchMode);
    bool newSong = false;
    for(const QJsonValue& value : songs) {
        const QJsonObject song = value.toObject();
        const QString id = song.value(u"id"_s).toString();
        if(!id.isEmpty() && !m_searchSongMatches.contains(id)) {
            m_searchSongMatches.insert(id, !precise || matchesFilter(terms, m_matchMode, songFields(song)));
            newSong = true;
        }
    }

    // A server that ignores songOffset can repeat a full page.
    m_searchSongOffset = newSong && songs.size() >= SearchSongPageSize
        ? offset + static_cast<int>(songs.size())
        : 0;
}

void SubsonicBrowser::searchMoreAlbumSongs()
{
    if(!m_filterMode || m_searchSongOffset <= 0 || m_filterTimer->isActive()) {
        return;
    }

    const auto terms = parseFilter(m_filterText, m_matchMode);
    for(QTreeWidgetItemIterator it{m_tree}; *it; ++it) {
        const auto* row = *it;
        const auto* parent = row->parent();
        if(row->data(0, KindRole).toInt() != Song || !parent || parent->data(0, KindRole).toInt() != Album
           || !parent->isExpanded() || m_searchSongMatches.contains(row->data(0, IdRole).toString())
           || !matchesFilter(terms, m_matchMode, songFields(row->data(0, JsonRole).toJsonObject()))) {
            continue;
        }

        // Use the album metadata to decide whether to look for more results. Only the server
        // response can confirm a match and undim the row.
        const int offset = m_searchSongOffset;
        const int generation = m_searchGeneration;
        m_searchSongOffset = -1;
        m_client->search(serverQueryFor(terms), 0, 0, SearchSongPageSize,
                         [this, generation, offset](const QJsonObject& result, const QString& error) {
            if(generation != m_searchGeneration || m_filterTimer->isActive()) {
                return;
            }
            if(!error.isEmpty()) {
                m_searchSongOffset = 0;
                return;
            }
            rememberSearchSongPage(asArray(result.value(u"song"_s)), offset);
            for(QTreeWidgetItemIterator rows{m_tree}; *rows; ++rows) {
                auto* track = *rows;
                if(track->data(0, KindRole).toInt() == Song && track->foreground(0).style() != Qt::NoBrush
                   && m_searchSongMatches.value(track->data(0, IdRole).toString())) {
                    for(int column = 0; column < m_tree->columnCount(); ++column) {
                        track->setForeground(column, {});
                    }
                }
            }
            searchMoreAlbumSongs();
        }, offset);
        return;
    }
}

void SubsonicBrowser::buildSearchTree(const QJsonObject& result)
{
    clearTree();

    const QList<FilterTerm> terms = parseFilter(m_filterText, m_matchMode);

    // Plain "contains" searches keep the server's own matching; once the user picks a word mode or
    // uses field:/negation syntax we re-filter the server results ourselves.
    const bool precise = needsLocalMatching(terms, m_matchMode);

    const auto filterArray = [&terms, this](
                                 const QJsonArray& array,
                                 const std::function<QHash<QString, QString>(const QJsonObject&)>& fieldsFn) {
        QJsonArray out;
        for(const QJsonValue& value : array) {
            const QJsonObject object = value.toObject();
            if(matchesFilter(terms, m_matchMode, fieldsFn(object))) {
                out.append(object);
            }
        }
        return out;
    };

    // search3 does its own (server-specific) matching, so re-filter its results so the chosen match
    // mode and any field:/negation syntax are actually honoured.
    QJsonArray artists = asArray(result.value(u"artist"_s));
    QJsonArray albums  = asArray(result.value(u"album"_s));
    QJsonArray songs   = asArray(result.value(u"song"_s));
    if(precise) {
        artists = filterArray(artists, artistFields);
        albums  = filterArray(albums, albumFields);
        songs   = filterArray(songs, songFields);
    }

    // Playlists aren't part of search3, so match them locally against their name and cached tracks.
    QList<QJsonObject> playlistMatches;
    for(const QJsonObject& playlist : m_playlists) {
        const QString id = playlist.value(u"id"_s).toString();
        if(matchesFilter(terms, m_matchMode, playlistFields(playlist, m_playlistEntries.value(id)))) {
            playlistMatches.push_back(playlist);
        }
    }

    int total{0};

    if(m_searchPlaylists && !playlistMatches.isEmpty()) {
        auto* header = createResultHeader(tr("Playlists (%1)").arg(playlistMatches.size()));
        m_tree->addTopLevelItem(header);
        for(const QJsonObject& playlist : playlistMatches) {
            createPlaylistItem(header, playlist);
        }
        total += playlistMatches.size();
    }

    if(m_searchArtists && !artists.isEmpty()) {
        auto* header = createResultHeader(tr("Artists (%1)").arg(artists.size()));
        m_tree->addTopLevelItem(header);
        for(const QJsonValue& value : artists) {
            addPlaceholder(createArtistItem(value.toObject(), header));
        }
        total += artists.size();
    }

    if(m_searchAlbums && !albums.isEmpty()) {
        auto* header = createResultHeader(tr("Albums (%1)").arg(albums.size()));
        m_tree->addTopLevelItem(header);
        for(const QJsonValue& value : albums) {
            addPlaceholder(createAlbumItem(header, value.toObject()));
        }
        total += albums.size();
    }

    if(m_searchSongs && !songs.isEmpty()) {
        auto* header = createResultHeader(tr("Songs (%1)").arg(songs.size()));
        m_tree->addTopLevelItem(header);
        for(const QJsonValue& value : songs) {
            createSongItem(header, value.toObject());
        }
        total += songs.size();
    }

    if(total == 0) {
        setStatus(tr("No matches."));
        return;
    }

    setStatus(tr("%1 result(s)").arg(total));
}

void SubsonicBrowser::setStatus(const QString& text)
{
    m_status->setText(text);
    m_status->setToolTip(text);
}
} // namespace Fooyin::Subsonic
