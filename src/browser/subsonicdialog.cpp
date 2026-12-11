/*
 * Fooyin Subsonic plugin
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "subsonicdialog.h"

#include "subsonicbrowser.h"
#include <QVBoxLayout>

namespace Fooyin::Subsonic {
SubsonicDialog::SubsonicDialog(std::shared_ptr<NetworkAccessManager> network, PlaylistInteractor* interactor,
                               SubsonicLibraryDownloader* libraryDownloads, SettingsManager* settings,
                               QWidget* parent)
    : QDialog{parent}
    , m_browser{new SubsonicBrowser{std::move(network), interactor, libraryDownloads, settings, this}}
{
    setWindowTitle(tr("Foonic Browser"));

    auto* layout = new QVBoxLayout{this};
    layout->addWidget(m_browser);

    resize(900, 600);
}
} // namespace Fooyin::Subsonic
