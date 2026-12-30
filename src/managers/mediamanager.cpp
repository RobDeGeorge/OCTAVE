#include "mediamanager.h"
#include "../util/audiooutput.h"
#include "../util/folderbrowser.h"
#include "../service/staticfiles.h"
#include "../util/perfscope.h"
#include "../util/units.h"
#include "settingsmanager.h"
#ifdef OCTAVE_WASM
#include "../platform/wasm/weblibrary.h"
#endif

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCryptographicHash>
#include <QStandardPaths>
#include <QElapsedTimer>
#include <QPointer>
#include <QPromise>
#include <QThread>
#include <QCoreApplication>
#include <QtConcurrent>
#include <QFutureWatcher>
#include <QDateTime>
#include <QStandardPaths>
#include <QJsonArray>
#include <QColor>
#include <QMediaDevices>
#include <QAudioDevice>

#ifdef OCTAVE_TAGLIB
#include <taglib/fileref.h>
#include <taglib/tiostream.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>
#include <taglib/mpegfile.h>
#include <taglib/id3v2tag.h>
#include <taglib/attachedpictureframe.h>
#include <taglib/mp4file.h>
#include <taglib/mp4tag.h>
#include <taglib/mp4coverart.h>
#include <taglib/flacfile.h>
#include <taglib/flacpicture.h>
#include <taglib/oggfile.h>
#include <taglib/vorbisfile.h>
#include <taglib/opusfile.h>
#include <taglib/xiphcomment.h>

// A TagLib file of type F for `filePath`. In the browser demo a song of the
// picked folder is read from the parts of the visitor's file read at pick
// time (WebMusicLibrary::tagStream), kept alive in `stream`; elsewhere TagLib
// opens the path. Declare `stream` before the result so it outlives it.
template <typename F>
static std::unique_ptr<F> openTags(const QString &filePath, std::unique_ptr<TagLib::IOStream> &stream)
{
#ifdef OCTAVE_WASM
    stream = WebMusicLibrary::tagStream(filePath);
    if (stream)
        return std::make_unique<F>(stream.get());
#else
    Q_UNUSED(stream);
#endif
    return std::make_unique<F>(filePath.toUtf8().constData());
}
#endif // OCTAVE_TAGLIB

#ifdef Q_OS_ANDROID
#include "../platform/androidmediabridge.h"
#include <QUrl>
#endif

#include <algorithm>
#include <cmath>
#include <memory>
#include <random>

#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcMedia, "octave.media")

// A cached cover is usable only if it has content: older builds wrote covers
// in place, so a power cut could leave a zero-byte file that the hash fast
// path would otherwise serve (blank art) forever.
static bool coverFileOk(const QString &path)
{
    const QFileInfo fi(path);
    return fi.isFile() && fi.size() > 0;
}

// ─── Static members ────────────────────────────────────────────────

const QStringList MediaManager::s_audioExtensions = {
    QStringLiteral(".mp3"),
    QStringLiteral(".m4a"),
    // Audio-only MP4 files: the same container as .m4a with a different
    // extension. Treat them as audio.
    QStringLiteral(".mp4"),
    QStringLiteral(".flac"),
    QStringLiteral(".ogg"),
    QStringLiteral(".opus"),
    QStringLiteral(".wav"),
};

QRegularExpression MediaManager::s_junkRe(
    QStringLiteral(
        "\\(Official\\s+Audio\\)"
        "|\\(Official\\s+Video\\)"
        "|\\(Official\\s+Music\\s+Video\\)"
        "|\\(Official\\s+Lyric\\s+Video\\)"
        "|\\(Lyrics?\\)"
        "|\\(Audio\\)"
        "|\\(Visuali[sz]er\\)"
        "|\\(Music\\s+Video\\)"
        "|\\(Live\\)"
        "|\\[Official\\]"
        "|\\[Official\\s+Audio\\]"
        "|\\[Official\\s+Video\\]"
        "|\\[HD\\]"
        "|\\[HQ\\]"
        "|\\[4K\\]"
        "|\\[Lyrics?\\]"
        "|\\(feat\\.\\s*[^)]*\\)"
        "|\\(ft\\.\\s*[^)]*\\)"
        "|\\[feat\\.\\s*[^\\]]*\\]"
        "|\\[ft\\.\\s*[^\\]]*\\]"
    ),
    QRegularExpression::CaseInsensitiveOption
);

QRegularExpression MediaManager::s_trackNumRe(
    QStringLiteral("^\\d{1,3}\\s*[-._)\\s]\\s*")
);

// ─── Helper: does a filename end with a known audio extension? ─────
// Keep in sync with MediaManager::s_audioExtensions above.
static const QStringList s_audioExts = {
    QStringLiteral(".mp3"), QStringLiteral(".m4a"), QStringLiteral(".mp4"),
    QStringLiteral(".flac"), QStringLiteral(".ogg"), QStringLiteral(".opus"),
    QStringLiteral(".wav")
};

// What the player is given for a library file: in the browser demo a file
// of the picked folder plays from the browser's blob: URL
static QUrl sourceUrl(const QString &filePath)
{
#ifdef OCTAVE_WASM
    return WebMusicLibrary::sourceUrl(filePath);
#else
    return QUrl::fromLocalFile(filePath);
#endif
}

static bool hasAudioExtension(const QString &filename)
{
    const QString lower = filename.toLower();
    for (const QString &ext : s_audioExts) {
        if (lower.endsWith(ext))
            return true;
    }
    return false;
}

// ─── Helper: sort key (strip punctuation, lowercase) ───────────────
static QString cleanForSort(const QString &filename)
{
    static QRegularExpression re(QStringLiteral("[^\\w\\s]|_"));
    return QString(filename).toLower().replace(re, QString());
}

// Alphabetical, by cleanForSort. The keys are made once each: made in the
// comparison, a big playlist ran the expression tens of thousands of times
static void sortByName(QStringList &files)
{
    QList<QPair<QString, QString>> keyed;   // sort key, file
    keyed.reserve(files.size());
    for (const QString &f : std::as_const(files))
        keyed.append({cleanForSort(f), f});
    std::stable_sort(keyed.begin(), keyed.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    for (qsizetype i = 0; i < files.size(); ++i)
        files[i] = keyed.at(i).second;
}

std::atomic<int> MediaManager::s_tagReads{0};
std::atomic<int> MediaManager::s_guiTagReads{0};

#ifdef OCTAVE_TAGLIB
namespace {
constexpr int kWarmBatch = 50;   // files per delivery of the background tag pass
constexpr int kWarmSaveMs = 30000;   // the tag store is written this often while a pass runs
}
#endif

// ─── Constructor ───────────────────────────────────────────────────

MediaManager::MediaManager(QObject *parent)
    : QObject(parent)
{
    m_player = new QMediaPlayer(this);
    m_audioOutput = new QAudioOutput(this);
    m_player->setAudioOutput(m_audioOutput);
    m_audioOutput->setVolume(0.5f);

    // QAudioOutput stays on the device that was the default when it was
    // made. Re-pick whenever the outputs change, so an output that goes away
    // and comes back (HDMI audio across a display sleep, a USB DAC, the
    // picked earbuds) doesn't leave playback silently bound to the old one.
    m_mediaDevices = new QMediaDevices(this);
    connect(m_mediaDevices, &QMediaDevices::audioOutputsChanged,
            this, &MediaManager::_apply_output_device);

    // Ducking ramp: fast attack so a prompt is not stepped on, slower release
    // so music does not jump back up between sentences.
    m_duckAnim.setEasingCurve(QEasingCurve::OutCubic);
    connect(&m_duckAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        m_duckCurrent = v.toFloat();
        applyOutputVolume();
    });

    // Directories — use application dir as base.
    // On Android, applicationDirPath is /data/app/.../lib (not writable by us),
    // so use the standard Music location for default library + app's
    // writable data dir for temp.
    m_backendDir = QCoreApplication::applicationDirPath();
#ifdef Q_OS_ANDROID
    m_defaultMediaDir = QStandardPaths::writableLocation(QStandardPaths::MusicLocation);
    if (m_defaultMediaDir.isEmpty())
        m_defaultMediaDir = QStringLiteral("/sdcard/Music");
    m_tempDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                + QStringLiteral("/temp");
#else
    m_defaultMediaDir = m_backendDir + QStringLiteral("/media");
    m_tempDir = m_backendDir + QStringLiteral("/temp");
    // Installed builds: the app dir is read-only (C:\Program Files\OCTAVE, a
    // mounted AppImage, a signed .app). Fall back to per-user locations
    // instead of failing, or on Windows silently landing in VirtualStore.
    // A source checkout (writable build dir) keeps the old layout.
    if (!QFileInfo(m_backendDir).isWritable()) {
        const QString music = QStandardPaths::writableLocation(QStandardPaths::MusicLocation);
        m_defaultMediaDir = (music.isEmpty() ? QDir::homePath() : music) + QStringLiteral("/OCTAVE");
        m_tempDir = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
                    + QStringLiteral("/temp");
    }
#endif
    m_mediaDir = m_defaultMediaDir;

    // Connect player signals
    connect(m_player, &QMediaPlayer::durationChanged, this, &MediaManager::durationChanged);
    connect(m_player, &QMediaPlayer::positionChanged, this, &MediaManager::positionChanged);
    connect(m_player, &QMediaPlayer::mediaStatusChanged, this, &MediaManager::_handle_media_status);
    connect(m_player, &QMediaPlayer::errorOccurred, this, &MediaManager::_handle_player_error);
    connect(m_player, &QMediaPlayer::playbackStateChanged, this,
            [this](QMediaPlayer::PlaybackState state) { emit playbackStateChanged(static_cast<int>(state)); });

    // Position timer (100 ms) as a safety net for backends whose
    // QMediaPlayer::positionChanged is coarse. It only runs while playing so
    // an idle app does not wake ten times a second for nothing.
    m_positionTimer.setInterval(100);
    connect(&m_positionTimer, &QTimer::timeout, this, &MediaManager::_update_position);
    connect(this, &MediaManager::playStateChanged, this, [this](bool playing) {
        if (playing)
            m_positionTimer.start();
        else
            m_positionTimer.stop();
    });

    // The position used to be saved only on a skip, a pause or a clean
    // exit; a car cuts the power instead. save_playback_state() goes
    // through the settings' debounced, atomic write.
    m_positionSaveTimer.setInterval(10000);
    connect(&m_positionSaveTimer, &QTimer::timeout, this, &MediaManager::_save_playback_state_now);
    connect(this, &MediaManager::playStateChanged, this, [this](bool playing) {
        if (playing)
            m_positionSaveTimer.start();
        else
            m_positionSaveTimer.stop();
    });

    // Debounce timer for saving playback state (1s after last track change)
    m_saveStateTimer.setInterval(1000);
    m_saveStateTimer.setSingleShot(true);
    connect(&m_saveStateTimer, &QTimer::timeout, this, &MediaManager::_save_playback_state_now);

    // Pre-cache timer (80ms after track change, cache neighbors)
    m_precacheTimer.setInterval(80);
    m_precacheTimer.setSingleShot(true);
    connect(&m_precacheTimer, &QTimer::timeout, this, &MediaManager::_precache_neighbors_start);

    _ensure_directories();
    // Extracted covers are content-addressed (album id hash) and stay in the
    // temp dir across runs; wiping them here made every cover a fresh TagLib
    // read + JPEG write on each boot. _manage_cache() only bounds the covers
    // this run knows about, so trim the oldest leftovers once at startup.
    _prune_cover_dir();

    // Display names
    m_displayNamesPath = SettingsManager::getAppDataDir() + QStringLiteral("/display_names.json");
    m_metaStorePath = SettingsManager::getAppDataDir() + QStringLiteral("/metadata_cache.json");
    _load_meta_store();
    m_metaStoreSaveTimer.setSingleShot(true);
    m_metaStoreSaveTimer.setInterval(2000);
    connect(&m_metaStoreSaveTimer, &QTimer::timeout, this, &MediaManager::_save_meta_store);
    _load_display_names();
}

MediaManager::~MediaManager()
{
    // Flush any pending debounced save
    if (m_saveStateTimer.isActive()) {
        m_saveStateTimer.stop();
        _save_playback_state_now();
    }
    if (m_player) {
        m_player->stop();
    }
    m_positionTimer.stop();
    m_positionSaveTimer.stop();
    m_precacheTimer.stop();
    // Workers still running use this object (cover extraction, colours) or
    // would report to it: stop the tag pass and wait for all of them
    if (m_warmCancel)
        m_warmCancel->store(true);
    for (QFuture<void> &work : m_background)
        work.waitForFinished();
    // What the tag pass read and had not delivered yet (its batches arrive
    // through the event loop, which is not coming back), then the store:
    // the next start goes on from here instead of reading it all again
    if (m_warmDrain)
        m_warmDrain();
    m_warmDrain = nullptr;
    _save_meta_store();
    _save_display_names_if_changed();
}

void MediaManager::_track(const QFuture<void> &work)
{
    m_background.removeIf([](const QFuture<void> &f) { return f.isFinished(); });
    m_background.append(work);
}

// ─── Settings manager wiring ───────────────────────────────────────

void MediaManager::setSettingsManager(SettingsManager *sm)
{
    if (m_settingsManager)
        return; // guard against double init

    m_settingsManager = sm;
    if (!m_settingsManager)
        return;

    // Set library root from settings and scan
    set_library_root(m_settingsManager->mediaFolder());

    // Connect to future media folder changes
    connect(m_settingsManager, &SettingsManager::mediaFolderChanged,
            this, &MediaManager::set_library_root);

    // The output the user picked in Settings > Media
    connect(m_settingsManager, &SettingsManager::audioOutputDeviceChanged,
            this, &MediaManager::_apply_output_device);
    _apply_output_device();

    // Restore last playback state after library is scanned
    QTimer::singleShot(500, this, &MediaManager::_restore_playback_state);

    // Album Art Capture (the theme following the playing art) is NowPlaying's
    // rule: it knows whether the phone or this player is the source
}

// ─── Path safety ───────────────────────────────────────────────────

bool MediaManager::_is_safe_path(const QString &basePath, const QString &targetPath)
{
    QFileInfo baseInfo(basePath);
    QFileInfo targetInfo(targetPath);
    const QString base = baseInfo.canonicalFilePath();
    const QString target = targetInfo.canonicalFilePath().isEmpty()
                               ? QDir::cleanPath(QFileInfo(targetPath).absoluteFilePath())
                               : targetInfo.canonicalFilePath();
    // Both are Qt paths, which use '/' on every system. Comparing against
    // QDir::separator() ('\\' on Windows) refused every file there: nothing in
    // a library folder played and no tag was read
    if (base.isEmpty())
        return false;
    return target == base || target.startsWith(base.endsWith(QLatin1Char('/')) ? base : base + QLatin1Char('/'));
}

QString MediaManager::_sanitize_metadata(const QString &text, int maxLength)
{
    if (text.isEmpty())
        return text;

    // Per code point, not per UTF-16 unit: an emoji is a surrogate pair and
    // each half on its own counts as unprintable. Zero-width (non-)joiners
    // stay so joined emoji sequences keep together.
    QString sanitized;
    sanitized.reserve(text.size());
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        if (ch.isHighSurrogate() && i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
            const char32_t ucs4 = QChar::surrogateToUcs4(ch, text.at(i + 1));
            if (QChar::isPrint(ucs4)) {
                sanitized.append(ch);
                sanitized.append(text.at(i + 1));
            } else {
                sanitized.append(QLatin1Char(' '));
            }
            ++i;
        } else if (ch.isPrint() || ch == QLatin1Char(' ') || ch.unicode() == 0x200D || ch.unicode() == 0x200C) {
            sanitized.append(ch);
        } else {
            sanitized.append(QLatin1Char(' '));
        }
    }

    // Collapse multiple spaces and strip
    sanitized = sanitized.simplified();

    if (sanitized.size() > maxLength) {
        qsizetype cut = maxLength - 3;
        if (cut > 0 && sanitized.at(cut - 1).isHighSurrogate())
            --cut;   // don't split an emoji
        sanitized = sanitized.left(cut) + QStringLiteral("...");
    }
    return sanitized;
}

// ─── Directory helpers ─────────────────────────────────────────────

void MediaManager::_ensure_directories()
{
    QDir dir;
    if (!dir.exists(m_mediaDir)) {
        dir.mkpath(m_mediaDir);
        qCInfo(lcMedia) << "Created media directory:" << m_mediaDir;
    }
    if (!dir.exists(m_tempDir)) {
        dir.mkpath(m_tempDir);
        qCInfo(lcMedia) << "Created temp directory:" << m_tempDir;
    }
}

// Keep at most m_maxCacheFiles cover files on disk, dropping the least
// recently read ones (covers from removed tracks would otherwise accumulate
// forever now that the temp dir survives restarts).
void MediaManager::_prune_cover_dir()
{
    QDir tempDir(m_tempDir);
    QFileInfoList covers = tempDir.entryInfoList({QStringLiteral("cover_*")}, QDir::Files);
    const int excess = covers.size() - m_maxCacheFiles;
    if (excess <= 0)
        return;
    std::sort(covers.begin(), covers.end(), [](const QFileInfo &a, const QFileInfo &b) {
        return a.lastRead() < b.lastRead();
    });
    for (int i = 0; i < excess; ++i)
        QFile::remove(covers[i].absoluteFilePath());
    qCInfo(lcMedia) << "Pruned" << excess << "stale cover files from" << m_tempDir;
}

void MediaManager::clearTempFilesInternal()
{
    QDir tempDir(m_tempDir);
    if (tempDir.exists()) {
        const QFileInfoList entries = tempDir.entryInfoList(QDir::Files);
        for (const QFileInfo &fi : entries) {
            QFile::remove(fi.absoluteFilePath());
        }
    }
    // Ensure directory exists
    QDir().mkpath(m_tempDir);
}

// ─── Position timer ────────────────────────────────────────────────

// Where playback is, and whether it is playing. For audio, Qt's browser
// player reports position 0 and StoppedState while it plays (only the page's
// timeupdate events, ~4 a second, carry the time), so the 100 ms tick never
// fed the visualizer and every resume looked like a failed start: there the
// <audio> element is asked
qint64 MediaManager::_player_position() const
{
#ifdef OCTAVE_WASM
    const qint64 web = WebMusicLibrary::playerPositionMs();
    if (web >= 0)
        return web;
#endif
    return m_player->position();
}

bool MediaManager::_player_playing() const
{
#ifdef OCTAVE_WASM
    const int web = WebMusicLibrary::playerPlaying();
    if (web >= 0)
        return web == 1;
#endif
    return m_player->playbackState() == QMediaPlayer::PlayingState;
}

void MediaManager::_update_position()
{
    OCTAVE_PERF_SCOPE("media._update_position");
    if (_player_playing()) {
        emit positionChanged(_player_position());
    }
}

// ─── Media status / error handling ─────────────────────────────────

void MediaManager::_handle_media_status(QMediaPlayer::MediaStatus status)
{
    if (status == QMediaPlayer::EndOfMedia) {
        qCInfo(lcMedia) << "Song ended, playing next track";
        next_track();
    } else if (status == QMediaPlayer::LoadedMedia || status == QMediaPlayer::BufferedMedia) {
        if (!m_pendingSeekFile.isEmpty()) {
            if (m_player->source().toLocalFile() == m_pendingSeekFile)
                m_player->setPosition(m_pendingSeekMs);
            m_pendingSeekFile.clear();
        }
        // The file decodes: this is what "recovered" actually means
        if (m_recoveryAttempts)
            qCInfo(lcMedia) << "Playback recovered for:" << m_recoveryFile;
        m_recoveryAttempts = 0;
        m_consecutiveBadTracks = 0;
    } else if (status == QMediaPlayer::StalledMedia || status == QMediaPlayer::InvalidMedia) {
        if (!m_isPlaying)
            return;   // a stopped player keeps reporting its last failure
        qCWarning(lcMedia) << (status == QMediaPlayer::StalledMedia ? "Media stalled - attempting recovery"
                                                                     : "Invalid media - attempting recovery");
        _attempt_playback_recovery();
    }
}

void MediaManager::_handle_player_error(QMediaPlayer::Error error, const QString &errorString)
{
    if (!m_isPlaying) {
        qCDebug(lcMedia) << "Player error while stopped" << error << ":" << errorString;
        return;
    }
    qCWarning(lcMedia) << "Player error" << error << ":" << errorString;
    _attempt_playback_recovery();
}

static constexpr int kMaxRecoveryAttempts = 2;        // per file, then skip it
// A resume after a pause this long reloads the track at its position rather
// than calling play(): after a long pause the audio sink can come back
// silent while the player reports PlayingState (seen on the Orange Pi; only
// a skip brought the sound back).
static constexpr qint64 kLongPauseMs = 30 * 1000;

QVariantList MediaManager::audioOutputs() const
{
    return AudioOutput::list();
}

QString MediaManager::currentAudioOutput() const
{
    return m_audioOutput->device().description();
}

void MediaManager::_apply_output_device()
{
    const QString wanted = m_settingsManager ? m_settingsManager->audioOutputDevice() : QString();
    const QAudioDevice device = AudioOutput::preferred(wanted);
    if (!device.isNull() && device != m_audioOutput->device()) {
        qCInfo(lcMedia) << "Audio output changed, now using:" << device.description()
                        << (wanted.isEmpty() ? "(system default)"
                            : QString::fromUtf8(device.id()) == wanted ? "(picked)" : "(picked one absent: default)");
        m_audioOutput->setDevice(device);
    }
    emit audioOutputsChanged();
}

// Reload filePath at position (ms), which gives the player a fresh audio
// sink. Clear first: Qt does not reload a source identical to the current one.
void MediaManager::_reseat_source(const QString &filePath, qint64 position)
{
    // A seek straight after setSource is dropped (playback restarts at 0),
    // so it waits for LoadedMedia in _handle_media_status. Set first:
    // LoadedMedia can arrive during setSource itself.
    m_pendingSeekFile.clear();
    m_player->setSource(QUrl());
    m_pendingSeekFile = position > 0 ? filePath : QString();
    m_pendingSeekMs = position;
    m_player->setSource(sourceUrl(filePath));
}
static constexpr int kMaxConsecutiveBadTracks = 10;   // then stop instead of looping the library

// Re-seat the current source and resume playback. Capped per file: after
// kMaxRecoveryAttempts the track is skipped (a tag-only stub or a truncated
// file never becomes playable), and after kMaxConsecutiveBadTracks skips
// playback stops.
// Status/error driven calls are ignored while nothing is playing (a stopped
// player keeps reporting the last failure); toggle_play passes force.
void MediaManager::_attempt_playback_recovery(bool force)
{
    if (!m_isPlaying && !force)
        return;
    const QString currentFile = get_current_file();
    if (currentFile.isEmpty()) {
        qCWarning(lcMedia) << "Recovery failed - no current file";
        return;
    }

    if (currentFile != m_recoveryFile) {
        m_recoveryFile = currentFile;
        m_recoveryAttempts = 0;
    }
    if (++m_recoveryAttempts > kMaxRecoveryAttempts) {
        qCCritical(lcMedia) << "Giving up on" << currentFile << "after" << kMaxRecoveryAttempts
                            << "recovery attempts; skipping it";
        _skip_bad_track();
        return;
    }

    const qint64 position = _player_position();
    const bool wasPlaying = m_isPlaying;

    const QString filePath = _get_file_path(currentFile);
    if (filePath.isEmpty() || !QFile::exists(filePath)) {
        qCWarning(lcMedia) << "Recovery failed - file missing:" << filePath;
        _skip_bad_track();
        return;
    }

    qCInfo(lcMedia) << "Recovering playback for:" << currentFile << "at" << position << "ms"
                    << "(attempt" << m_recoveryAttempts << "/" << kMaxRecoveryAttempts << ")";

    // Clear then re-set the source: Qt does not reload (or re-report an
    // error for) a source identical to the current one.
    _reseat_source(filePath, position);

    if (wasPlaying) {
        m_player->play();
        m_isPlaying = true;
        m_isPaused = false;
    }

    // Restore mute state after recovery
    if (m_isMuted)
        m_audioOutput->setVolume(0.0f);

    emit playStateChanged(m_isPlaying);
}

// The current file is unplayable: move on, or stop if the whole playlist is
// turning out that way. advance moves on even when nothing is playing yet
// (play_file was asked to start a missing file).
void MediaManager::_skip_bad_track(bool advance)
{
    m_recoveryAttempts = 0;
    m_recoveryFile.clear();
    ++m_consecutiveBadTracks;
    const int limit = qMin(kMaxConsecutiveBadTracks, qMax(1, int(m_currentPlaylist.size())));
    if (m_consecutiveBadTracks >= limit) {
        qCCritical(lcMedia) << m_consecutiveBadTracks << "unplayable tracks in a row; stopping playback";
        m_consecutiveBadTracks = 0;
        m_player->stop();
        m_player->setSource(QUrl());   // no more status/error events for it
        m_isPlaying = false;
        m_isPaused = true;
        emit playStateChanged(false);
        return;
    }
    if (m_isPlaying || advance)
        next_track();
}

// ─── Metadata caching (TagLib) ─────────────────────────────────────

void MediaManager::_cache_metadata(const QString &filename)
{
    if (m_metadataCache.contains(filename))
        return;
    const QString filePath = _get_file_path(filename);
    if (filePath.isEmpty())
        return;
    MediaMetadata stored;
    if (_meta_from_store(filename, filePath, &stored)) {
        m_metadataCache.insert(filename, stored);
        return;   // cover, if any, is found by get_album_art()'s hash fast path
    }
    _cache_metadata_from_file(filename);
    if (m_metadataCache.contains(filename))
        _meta_to_store(filename, filePath, m_metadataCache.value(filename));
}

// ---------------------------------------------------------------------------
// Persistent tag store
// ---------------------------------------------------------------------------
void MediaManager::_load_meta_store()
{
    QFile f(m_metaStorePath);
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("version")).toInt() == 1)
        m_metaStore = root.value(QStringLiteral("files")).toObject();
    qCInfo(lcMedia) << "Loaded tag store with" << m_metaStore.size() << "entries";
}

void MediaManager::_save_meta_store()
{
    if (!m_metaStoreDirty)
        return;
    m_metaStoreSaveTimer.stop();
    QJsonObject root;
    root[QStringLiteral("version")] = 1;
    root[QStringLiteral("files")] = m_metaStore;
    // QSaveFile (temp + fsync + rename): a power cut leaves the old store or
    // the new one, never a truncated one
    const QByteArray data = QJsonDocument(root).toJson(QJsonDocument::Compact);
    QSaveFile f(m_metaStorePath);
    if (f.open(QIODevice::WriteOnly) && f.write(data) == data.size() && f.commit()) {
        m_metaStoreDirty = false;   // only once the write succeeded: a failed one retries later
    } else {
        qCWarning(lcMedia) << "Could not write tag store:" << f.errorString();
    }
}

bool MediaManager::_meta_from_store(const QString &filename, const QString &filePath, MediaMetadata *out)
{
    if (!m_metaStore.contains(filename))
        return false;
    const QJsonValue v = m_metaStore.value(filename);
    const QJsonObject e = v.toObject();
    const QFileInfo fi(filePath);
    if (!v.isObject() || !fi.exists() || e.value(QStringLiteral("size")).toDouble() != double(fi.size())
        || qint64(e.value(QStringLiteral("mtime")).toDouble()) != fi.lastModified().toSecsSinceEpoch()) {
        // Deleted, renamed or rewritten track: drop the entry so the store
        // stays bounded by the current library, not by everything ever seen.
        m_metaStore.remove(filename);
        m_metaStoreDirty = true;
        m_metaStoreSaveTimer.start();
        return false;
    }
    out->title = e.value(QStringLiteral("title")).toString();
    out->artist = e.value(QStringLiteral("artist")).toString();
    out->album = e.value(QStringLiteral("album")).toString();
    out->durationSeconds = e.value(QStringLiteral("duration")).toInt();
    return true;
}

void MediaManager::_meta_to_store(const QString &filename, const QString &filePath, const MediaMetadata &meta)
{
    const QFileInfo fi(filePath);
    if (!fi.exists())
        return;
    QJsonObject e;
    e[QStringLiteral("title")] = meta.title;
    e[QStringLiteral("artist")] = meta.artist;
    e[QStringLiteral("album")] = meta.album;
    e[QStringLiteral("duration")] = meta.durationSeconds;
    e[QStringLiteral("size")] = double(fi.size());
    e[QStringLiteral("mtime")] = double(fi.lastModified().toSecsSinceEpoch());
    m_metaStore[filename] = e;
    m_metaStoreDirty = true;
    m_metaStoreSaveTimer.start();
}

QString MediaManager::_cached_art_url_for(const QString &albumId) const
{
    const QByteArray hash = QCryptographicHash::hash((albumId + QStringLiteral("_0")).toUtf8(),
                                                     QCryptographicHash::Sha256).toHex().left(16);
    for (const char *ext : {"jpg", "png", "gif", "img"}) {
        const QString path = m_tempDir + QStringLiteral("/cover_") + QString::fromLatin1(hash)
                             + QLatin1Char('.') + QLatin1String(ext);
        if (coverFileOk(path))
            return QUrl::fromLocalFile(path).toString();
    }
    return {};
}

QString MediaManager::_extract_art_for(const QString &filePath, const QString &albumId)
{
    // Pure with respect to the caches: reads the file, may write one cover
    // into m_tempDir. Safe to call from a worker thread.
    const QString ext = QFileInfo(filePath).suffix().toLower();
    if (ext == QStringLiteral("mp3"))
        return _extract_album_art_mp3(filePath, albumId);
    if (ext == QStringLiteral("m4a") || ext == QStringLiteral("mp4") || ext == QStringLiteral("aac"))
        return _extract_album_art_mp4(filePath, albumId);
    if (ext == QStringLiteral("flac"))
        return _extract_album_art_flac(filePath, albumId);
    if (ext == QStringLiteral("ogg") || ext == QStringLiteral("opus"))
        return _extract_album_art_ogg(filePath, albumId);
    return {};
}

void MediaManager::_cache_metadata_from_file(const QString &filename)
{
    if (m_metadataCache.contains(filename))
        return;

    const QString filePath = _get_file_path(filename);
    if (filePath.isEmpty())
        return;

    const QString displayName = _get_original_filename(filename);
    const QString baseName = QFileInfo(displayName).completeBaseName();

#ifdef Q_OS_ANDROID
    // Android: use MediaMetadataRetriever via JNI (no TagLib cross-compile).
    // Returns "title\n<t>\nartist\n<a>\nalbum\n<al>\nduration\n<secs>".
    QString meta = OctaveAndroid::readMetadata(filePath);
    QString title, artist, album;
    int duration = 0;
    if (!meta.isEmpty()) {
        const QStringList lines = meta.split(QLatin1Char('\n'));
        for (int i = 0; i + 1 < lines.size(); i += 2) {
            const QString &k = lines.at(i);
            const QString &v = lines.at(i + 1);
            if      (k == QLatin1String("title"))    title    = v;
            else if (k == QLatin1String("artist"))   artist   = v;
            else if (k == QLatin1String("album"))    album    = v;
            else if (k == QLatin1String("duration")) duration = v.toInt();
        }
    }
    if (title.isEmpty())  title  = baseName;
    if (artist.isEmpty()) artist = QStringLiteral("Unknown Artist");
    if (album.isEmpty())  album  = QStringLiteral("Unknown Album");
    m_metadataCache.insert(filename, {title, artist, album, duration});

    // Album art: extract embedded picture to the temp dir.
    const QString albumId = _get_album_id(filename);
    if (!m_albumArtCache.contains(albumId)) {
        _manage_cache(albumId);
        m_accessCount[albumId] = m_accessCount.value(albumId, 0) + 1;

        const QByteArray cacheKey = (albumId + QStringLiteral("_0")).toUtf8();
        const QByteArray hash = QCryptographicHash::hash(cacheKey, QCryptographicHash::Sha256).toHex().left(16);
        const QString tempPath = m_tempDir + QStringLiteral("/cover_")
                                + QString::fromLatin1(hash) + QStringLiteral(".jpg");
        if (!coverFileOk(tempPath) && OctaveAndroid::extractAlbumArt(filePath, tempPath)
            && coverFileOk(tempPath)) {
            m_albumArtCache.insert(albumId, QUrl::fromLocalFile(tempPath).toString());
        } else if (coverFileOk(tempPath)) {
            m_albumArtCache.insert(albumId, QUrl::fromLocalFile(tempPath).toString());
        }
    }
    return;
#elif !defined(OCTAVE_TAGLIB)
    // Non-Android mobile (iOS, future): no TagLib yet. Filename-only fallback.
    m_metadataCache.insert(filename, {baseName, QStringLiteral("Unknown Artist"),
                                      QStringLiteral("Unknown Album"), 0});
    return;
#else
    m_metadataCache.insert(filename, _read_tags(filePath, baseName));

    // Also extract album art from the same file read
    const QString albumId = _get_album_id(filename);
    if (!m_albumArtCache.contains(albumId)) {
        _manage_cache(albumId);
        m_accessCount[albumId] = m_accessCount.value(albumId, 0) + 1;

        QString artUrl = _cached_art_url_for(albumId);
        if (artUrl.isEmpty())
            artUrl = _extract_art_for(filePath, albumId);
        if (!artUrl.isEmpty()) {
            m_albumArtCache.insert(albumId, artUrl);
        }
    }
#endif // OCTAVE_TAGLIB
}

#ifdef OCTAVE_TAGLIB
MediaMetadata MediaManager::_read_tags(const QString &filePath, const QString &baseName)
{
    // Pure TagLib read; safe on a worker thread.
    s_tagReads.fetch_add(1, std::memory_order_relaxed);
    if (QCoreApplication::instance() && QThread::currentThread() == QCoreApplication::instance()->thread())
        s_guiTagReads.fetch_add(1, std::memory_order_relaxed);
    std::unique_ptr<TagLib::IOStream> stream;
    const auto fileRef = openTags<TagLib::FileRef>(filePath, stream);
    if (fileRef->isNull() || !fileRef->tag())
        return {baseName, QStringLiteral("Unknown Artist"), QStringLiteral("Unknown Album"), 0};

    TagLib::Tag *tag = fileRef->tag();
    TagLib::AudioProperties *props = fileRef->audioProperties();

    QString artist = QString::fromStdString(tag->artist().to8Bit(true));
    QString album = QString::fromStdString(tag->album().to8Bit(true));
    QString title = QString::fromStdString(tag->title().to8Bit(true));
    const int duration = props ? props->lengthInSeconds() : 0;

    if (artist.isEmpty()) artist = QStringLiteral("Unknown Artist");
    if (album.isEmpty()) album = QStringLiteral("Unknown Album");
    if (title.isEmpty()) title = baseName;

    return {_sanitize_metadata(title), _sanitize_metadata(artist), _sanitize_metadata(album), duration};
}
#endif

void MediaManager::_emit_metadata(const QString &filename)
{
    if (!m_metadataCache.contains(filename))
        _cache_metadata(filename);

    const MediaMetadata &meta = m_metadataCache[filename];
    emit metadataChanged(meta.title, meta.artist, meta.album);
}

QString MediaManager::_get_album_id(const QString &filename)
{
    if (!m_metadataCache.contains(filename))
        _cache_metadata(filename);

    if (m_metadataCache.contains(filename)) {
        const MediaMetadata &meta = m_metadataCache[filename];
        // When album is unknown (common for untagged files), each track
        // likely has its own unique cover art, so include the filename
        // to avoid all "Unknown Album" tracks sharing one cached image.
        if (meta.album == QStringLiteral("Unknown Album"))
            return meta.album + QStringLiteral("_") + meta.artist + QStringLiteral("_") + filename;
        return meta.album + QStringLiteral("_") + meta.artist;
    }

    // Fallback: SHA256 hash of filename
    QByteArray hash = QCryptographicHash::hash(filename.toUtf8(), QCryptographicHash::Sha256);
    return QString::fromLatin1(hash.toHex().left(16));
}

void MediaManager::_manage_cache(const QString &newAlbumId)
{
    if (m_albumArtCache.size() < m_maxCacheFiles)
        return;

    // Find least recently accessed item
    QString leastUsed;
    int leastCount = INT_MAX;
    for (auto it = m_accessCount.constBegin(); it != m_accessCount.constEnd(); ++it) {
        if (it.key() != newAlbumId && it.value() < leastCount) {
            leastCount = it.value();
            leastUsed = it.key();
        }
    }

    if (leastUsed.isEmpty())
        return;

    // Remove cached file from disk
    if (m_albumArtCache.contains(leastUsed)) {
        QString url = m_albumArtCache.value(leastUsed);
        QString filePath = QUrl(url).toLocalFile();
        if (!filePath.isEmpty())
            QFile::remove(filePath);
        m_albumArtCache.remove(leastUsed);
    }
    m_accessCount.remove(leastUsed);

    qCInfo(lcMedia) << "Cache managed. New size:" << m_albumArtCache.size();
}

// ─── Album art extraction via TagLib ───────────────────────────────
// Without TagLib (Android, iOS) all four extractors return empty.

#ifndef OCTAVE_TAGLIB
QString MediaManager::_extract_album_art_mp3(const QString &, const QString &) { return {}; }
QString MediaManager::_extract_album_art_mp4(const QString &, const QString &) { return {}; }
QString MediaManager::_extract_album_art_flac(const QString &, const QString &) { return {}; }
QString MediaManager::_extract_album_art_ogg(const QString &, const QString &) { return {}; }
#else

// Write a cover into the temp dir unless a non-empty one is already there,
// via QSaveFile so a power cut mid-write can't leave a truncated cover that
// every later boot would serve. Returns the file URL, or {} if it failed.
static QString writeCoverFile(const QString &path, const TagLib::ByteVector &data)
{
    if (!coverFileOk(path)) {
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly)
            || out.write(data.data(), qint64(data.size())) != qint64(data.size())
            || !out.commit()) {
            qCWarning(lcMedia) << "Could not write cover" << path << ":" << out.errorString();
            return {};
        }
    }
    return QUrl::fromLocalFile(path).toString();
}

QString MediaManager::_extract_album_art_mp3(const QString &filePath, const QString &albumId)
{
    std::unique_ptr<TagLib::IOStream> stream;
    const auto file = openTags<TagLib::MPEG::File>(filePath, stream);
    if (!file->isValid())
        return {};

    TagLib::ID3v2::Tag *id3v2 = file->ID3v2Tag();
    if (!id3v2)
        return {};

    TagLib::ID3v2::FrameList frames = id3v2->frameListMap()["APIC"];
    if (frames.isEmpty())
        return {};

    auto *frame = static_cast<TagLib::ID3v2::AttachedPictureFrame *>(frames.front());
    if (!frame || frame->picture().isEmpty())
        return {};

    // Determine extension from MIME
    QString mime = QString::fromStdString(frame->mimeType().to8Bit(false)).toLower();
    QString ext = QStringLiteral("jpg");
    if (mime.contains(QStringLiteral("png")))
        ext = QStringLiteral("png");
    else if (mime.contains(QStringLiteral("gif")))
        ext = QStringLiteral("gif");

    QByteArray cacheKey = (albumId + QStringLiteral("_0")).toUtf8();
    QByteArray hash = QCryptographicHash::hash(cacheKey, QCryptographicHash::Sha256).toHex().left(16);
    QString tempPath = m_tempDir + QStringLiteral("/cover_") + QString::fromLatin1(hash) + QStringLiteral(".") + ext;

    return writeCoverFile(tempPath, frame->picture());
}

QString MediaManager::_extract_album_art_mp4(const QString &filePath, const QString &albumId)
{
    std::unique_ptr<TagLib::IOStream> stream;
    const auto file = openTags<TagLib::MP4::File>(filePath, stream);
    if (!file->isValid())
        return {};

    TagLib::MP4::Tag *tag = file->tag();
    if (!tag)
        return {};

    TagLib::MP4::ItemMap items = tag->itemMap();
    if (!items.contains("covr"))
        return {};

    TagLib::MP4::CoverArtList covers = items["covr"].toCoverArtList();
    if (covers.isEmpty())
        return {};

    const TagLib::MP4::CoverArt &cover = covers.front();
    QString ext = (cover.format() == TagLib::MP4::CoverArt::PNG)
                      ? QStringLiteral("png")
                      : QStringLiteral("jpg");

    QByteArray cacheKey = (albumId + QStringLiteral("_0")).toUtf8();
    QByteArray hash = QCryptographicHash::hash(cacheKey, QCryptographicHash::Sha256).toHex().left(16);
    QString tempPath = m_tempDir + QStringLiteral("/cover_") + QString::fromLatin1(hash) + QStringLiteral(".") + ext;

    return writeCoverFile(tempPath, cover.data());
}

QString MediaManager::_extract_album_art_flac(const QString &filePath, const QString &albumId)
{
    std::unique_ptr<TagLib::IOStream> stream;
    const auto file = openTags<TagLib::FLAC::File>(filePath, stream);
    if (!file->isValid())
        return {};

    const TagLib::List<TagLib::FLAC::Picture *> &pics = file->pictureList();
    if (pics.isEmpty())
        return {};

    TagLib::FLAC::Picture *pic = pics.front();
    if (!pic || pic->data().isEmpty())
        return {};

    QString mime = QString::fromStdString(pic->mimeType().to8Bit(false)).toLower();
    QString ext = QStringLiteral("jpg");
    if (mime.contains(QStringLiteral("png")))
        ext = QStringLiteral("png");

    QByteArray cacheKey = (albumId + QStringLiteral("_0")).toUtf8();
    QByteArray hash = QCryptographicHash::hash(cacheKey, QCryptographicHash::Sha256).toHex().left(16);
    QString tempPath = m_tempDir + QStringLiteral("/cover_") + QString::fromLatin1(hash) + QStringLiteral(".") + ext;

    return writeCoverFile(tempPath, pic->data());
}

QString MediaManager::_extract_album_art_ogg(const QString &filePath, const QString &albumId)
{
    // .ogg is Vorbis, .opus is an Opus stream in the same Ogg container. Both
    // keep the cover in a XiphComment, but TagLib::Ogg::Vorbis::File rejects
    // an Opus stream (no Vorbis identification header), so pick the reader by
    // extension; the picture handling below is shared.
    const QString suffix = QFileInfo(filePath).suffix().toLower();
    std::unique_ptr<TagLib::IOStream> stream;
    std::unique_ptr<TagLib::Ogg::File> file;
    if (suffix == QStringLiteral("opus"))
        file = openTags<TagLib::Ogg::Opus::File>(filePath, stream);
    else
        file = openTags<TagLib::Ogg::Vorbis::File>(filePath, stream);
    if (!file->isValid())
        return {};

    auto *xiph = dynamic_cast<TagLib::Ogg::XiphComment *>(file->tag());
    if (!xiph)
        return {};

    const TagLib::List<TagLib::FLAC::Picture *> &pics = xiph->pictureList();
    if (pics.isEmpty())
        return {};

    TagLib::FLAC::Picture *pic = pics.front();
    if (!pic || pic->data().isEmpty())
        return {};

    QString mime = QString::fromStdString(pic->mimeType().to8Bit(false)).toLower();
    QString ext = QStringLiteral("jpg");
    if (mime.contains(QStringLiteral("png")))
        ext = QStringLiteral("png");

    QByteArray cacheKey = (albumId + QStringLiteral("_0")).toUtf8();
    QByteArray hash = QCryptographicHash::hash(cacheKey, QCryptographicHash::Sha256).toHex().left(16);
    QString tempPath = m_tempDir + QStringLiteral("/cover_") + QString::fromLatin1(hash) + QStringLiteral(".") + ext;

    return writeCoverFile(tempPath, pic->data());
}

#endif // OCTAVE_TAGLIB

// ─── Album art public API ──────────────────────────────────────────

QString MediaManager::get_album_art(const QString &filename)
{
    if (filename.isEmpty())
        return {};

    const QString albumId = _get_album_id(filename);
    m_accessCount[albumId] = m_accessCount.value(albumId, 0) + 1;

    // Return from cache if available
    if (m_albumArtCache.contains(albumId)) {
        return m_albumArtCache.value(albumId);
    }

    // Manage cache before adding
    _manage_cache(albumId);

    // A cover extracted on an earlier run is found by its hash with no tag parse
    QString artUrl = _cached_art_url_for(albumId);
    if (artUrl.isEmpty()) {
        const QString filePath = _get_file_path(filename);
        if (filePath.isEmpty() || !QFile::exists(filePath))
            return {};
        artUrl = _extract_art_for(filePath, albumId);
    }

    if (!artUrl.isEmpty()) {
        m_albumArtCache.insert(albumId, artUrl);
    }

    return artUrl;
}

// ─── Color extraction (k-means) ────────────────────────────────────

QString MediaManager::_extract_album_colors(const QString &imagePath)
{
    OCTAVE_PERF_SCOPE("media._extract_colors");
    QImage img(imagePath);
    if (img.isNull())
        return {};

    img = img.convertToFormat(QImage::Format_RGBA8888);
    img = img.scaled(50, 50, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);

    const uchar *bits = img.constBits();
    const int totalBytes = img.sizeInBytes();

    QVector<QVector<int>> pixels;
    pixels.reserve(totalBytes / 4);
    for (int i = 0; i < totalBytes; i += 4) {
        pixels.append({bits[i], bits[i + 1], bits[i + 2]});
    }

    QVector<QVector<int>> colors = _kmeans_colors(pixels, 5);

    // Sort by vibrancy (saturation * value)
    auto colorVibrancy = [](const QVector<int> &rgb) -> double {
        double r = rgb[0] / 255.0, g = rgb[1] / 255.0, b = rgb[2] / 255.0;
        double maxC = std::max({r, g, b});
        double minC = std::min({r, g, b});
        double s = (maxC == 0.0) ? 0.0 : (maxC - minC) / maxC;
        return s * maxC; // saturation * value
    };
    std::sort(colors.begin(), colors.end(), [&](const QVector<int> &a, const QVector<int> &b) {
        return colorVibrancy(a) > colorVibrancy(b);
    });

    // Calculate average luminance to determine dark/light
    auto luminance = [](const QVector<int> &rgb) -> double {
        return 0.299 * (rgb[0] / 255.0) + 0.587 * (rgb[1] / 255.0) + 0.114 * (rgb[2] / 255.0);
    };
    int sampleCount = std::min(static_cast<int>(pixels.size()), 1000);
    double avgLum = 0.0;
    for (int i = 0; i < sampleCount; ++i)
        avgLum += luminance(pixels[i]);
    avgLum /= sampleCount;
    bool isDark = avgLum < 0.5;

    return _generate_theme_from_colors(colors, isDark);
}

QVector<QVector<int>> MediaManager::_kmeans_colors(const QVector<QVector<int>> &pixels, int k, int maxIterations)
{
    OCTAVE_PERF_SCOPE("media._kmeans_colors");
    const int n = pixels.size();
    if (n == 0)
        return {};

    k = std::min(k, n);

    // Seed with deterministic random
    std::mt19937 rng(42);

    // Select initial centroids randomly
    QVector<int> indices(n);
    std::iota(indices.begin(), indices.end(), 0);
    std::shuffle(indices.begin(), indices.end(), rng);

    QVector<QVector<double>> centroids(k);
    for (int j = 0; j < k; ++j) {
        const QVector<int> &px = pixels[indices[j]];
        centroids[j] = {static_cast<double>(px[0]), static_cast<double>(px[1]), static_cast<double>(px[2])};
    }

    QVector<int> labels(n, 0);

    for (int iter = 0; iter < maxIterations; ++iter) {
        // Assign each pixel to nearest centroid
        for (int i = 0; i < n; ++i) {
            double minDist = std::numeric_limits<double>::max();
            for (int j = 0; j < k; ++j) {
                double dr = pixels[i][0] - centroids[j][0];
                double dg = pixels[i][1] - centroids[j][1];
                double db = pixels[i][2] - centroids[j][2];
                double d = dr * dr + dg * dg + db * db;
                if (d < minDist) {
                    minDist = d;
                    labels[i] = j;
                }
            }
        }

        // Update centroids
        bool converged = true;
        QVector<QVector<double>> newCentroids(k);
        for (int j = 0; j < k; ++j) {
            double sr = 0, sg = 0, sb = 0;
            int cnt = 0;
            for (int i = 0; i < n; ++i) {
                if (labels[i] == j) {
                    sr += pixels[i][0];
                    sg += pixels[i][1];
                    sb += pixels[i][2];
                    ++cnt;
                }
            }
            if (cnt > 0) {
                newCentroids[j] = {sr / cnt, sg / cnt, sb / cnt};
            } else {
                newCentroids[j] = centroids[j];
            }

            if (std::abs(newCentroids[j][0] - centroids[j][0]) > 1.0
                || std::abs(newCentroids[j][1] - centroids[j][1]) > 1.0
                || std::abs(newCentroids[j][2] - centroids[j][2]) > 1.0) {
                converged = false;
            }
        }

        centroids = newCentroids;
        if (converged)
            break;
    }

    QVector<QVector<int>> result(k);
    for (int j = 0; j < k; ++j) {
        result[j] = {static_cast<int>(centroids[j][0]),
                     static_cast<int>(centroids[j][1]),
                     static_cast<int>(centroids[j][2])};
    }
    return result;
}

// ─── Theme generation from extracted colors ────────────────────────

QString MediaManager::_generate_theme_from_colors(const QVector<QVector<int>> &colors, bool isDark)
{
    if (colors.isEmpty())
        return {};

    // ── Helpers (lambdas) ──────────────────────────────────────

    auto rgbToHex = [](const QVector<int> &rgb) -> QString {
        return QStringLiteral("#%1%2%3")
            .arg(qBound(0, rgb[0], 255), 2, 16, QLatin1Char('0'))
            .arg(qBound(0, rgb[1], 255), 2, 16, QLatin1Char('0'))
            .arg(qBound(0, rgb[2], 255), 2, 16, QLatin1Char('0'));
    };

    // Convert RGB [0-255] to HSV where H [0-360], S [0-1], V [0-1]
    auto rgbToHsv = [](double r, double g, double b, double &h, double &s, double &v) {
        r /= 255.0; g /= 255.0; b /= 255.0;
        double maxC = std::max({r, g, b});
        double minC = std::min({r, g, b});
        double delta = maxC - minC;
        v = maxC;
        s = (maxC == 0.0) ? 0.0 : delta / maxC;
        if (delta == 0.0) {
            h = 0.0;
        } else if (maxC == r) {
            h = 60.0 * std::fmod((g - b) / delta, 6.0);
        } else if (maxC == g) {
            h = 60.0 * ((b - r) / delta + 2.0);
        } else {
            h = 60.0 * ((r - g) / delta + 4.0);
        }
        if (h < 0.0) h += 360.0;
    };

    auto hsvToRgb = [](double h, double s, double v) -> QVector<int> {
        double c = v * s;
        double x = c * (1.0 - std::abs(std::fmod(h / 60.0, 2.0) - 1.0));
        double m = v - c;
        double r1 = 0, g1 = 0, b1 = 0;
        if (h < 60)       { r1 = c; g1 = x; }
        else if (h < 120) { r1 = x; g1 = c; }
        else if (h < 180) { g1 = c; b1 = x; }
        else if (h < 240) { g1 = x; b1 = c; }
        else if (h < 300) { r1 = x; b1 = c; }
        else              { r1 = c; b1 = x; }
        return {static_cast<int>((r1 + m) * 255),
                static_cast<int>((g1 + m) * 255),
                static_cast<int>((b1 + m) * 255)};
    };

    auto adjustBrightness = [&](const QVector<int> &rgb, double factor) -> QVector<int> {
        double h, s, v;
        rgbToHsv(rgb[0], rgb[1], rgb[2], h, s, v);
        v = qBound(0.0, v * factor, 1.0);
        return hsvToRgb(h, s, v);
    };

    auto adjustSaturation = [&](const QVector<int> &rgb, double factor) -> QVector<int> {
        double h, s, v;
        rgbToHsv(rgb[0], rgb[1], rgb[2], h, s, v);
        s = qBound(0.0, s * factor, 1.0);
        return hsvToRgb(h, s, v);
    };

    auto getLuminance = [](const QVector<int> &rgb) -> double {
        auto ch = [](int c) -> double {
            double f = c / 255.0;
            return (f <= 0.03928) ? f / 12.92 : std::pow((f + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * ch(rgb[0]) + 0.7152 * ch(rgb[1]) + 0.0722 * ch(rgb[2]);
    };

    auto getContrastRatio = [&](const QVector<int> &a, const QVector<int> &b) -> double {
        double l1 = getLuminance(a);
        double l2 = getLuminance(b);
        double lighter = std::max(l1, l2);
        double darker = std::min(l1, l2);
        return (lighter + 0.05) / (darker + 0.05);
    };

    auto getReadableTextColor = [&](const QVector<int> &bg) -> QVector<int> {
        double lum = getLuminance(bg);
        return (lum < 0.3) ? QVector<int>{245, 245, 245} : QVector<int>{25, 25, 25};
    };

    auto getSecondaryTextColor = [&](const QVector<int> &bg) -> QVector<int> {
        double lum = getLuminance(bg);
        return (lum < 0.3) ? QVector<int>{210, 210, 210} : QVector<int>{60, 60, 60};
    };

    auto capBrightness = [&](const QVector<int> &rgb, double maxBr = 0.85) -> QVector<int> {
        double h, s, v;
        rgbToHsv(rgb[0], rgb[1], rgb[2], h, s, v);
        if (v > maxBr) {
            v = maxBr;
            s = std::min(1.0, s * 1.1);
        }
        return hsvToRgb(h, s, v);
    };

    auto ensureIconContrast = [&](const QVector<int> &iconRgb, const QVector<int> &bgRgb, double minContrast = 3.0) -> QVector<int> {
        double contrast = getContrastRatio(iconRgb, bgRgb);
        if (contrast >= minContrast)
            return capBrightness(iconRgb);

        double bgLum = getLuminance(bgRgb);
        if (bgLum < 0.5) {
            // Dark background - brighten
            for (double factor : {1.3, 1.5, 1.8, 2.0, 2.5, 3.0}) {
                QVector<int> adjusted = adjustBrightness(iconRgb, factor);
                if (getContrastRatio(adjusted, bgRgb) >= minContrast)
                    return capBrightness(adjusted);
            }
            return {200, 180, 130}; // Fallback muted gold
        } else {
            // Light background - darken
            for (double factor : {0.7, 0.5, 0.4, 0.3, 0.2}) {
                QVector<int> adjusted = adjustBrightness(iconRgb, factor);
                if (getContrastRatio(adjusted, bgRgb) >= minContrast)
                    return adjusted;
            }
            return {50, 40, 30}; // Fallback dark
        }
    };

    // ── Extract palette colors ────────────────────────────────

    const QVector<int> &primaryRgb = colors[0];
    const QVector<int> &secondaryRgb = (colors.size() > 1) ? colors[1] : colors[0];
    const QVector<int> &tertiaryRgb = (colors.size() > 2) ? colors[2] : secondaryRgb;
    const QVector<int> &quaternaryRgb = (colors.size() > 3) ? colors[3] : tertiaryRgb;

    // Accent colors with saturation/brightness adjustments
    QVector<int> accent = adjustBrightness(adjustSaturation(primaryRgb, 1.4), 1.2);
    QVector<int> accent2 = adjustBrightness(adjustSaturation(secondaryRgb, 1.3), 1.15);
    QVector<int> accent3 = adjustBrightness(adjustSaturation(tertiaryRgb, 1.25), 1.1);
    QVector<int> accent4 = adjustBrightness(adjustSaturation(quaternaryRgb, 1.2), 1.05);

    QVector<int> navColor = adjustBrightness(accent, 0.7);
    QVector<int> navColor2 = adjustBrightness(accent2, 0.75);

    // ── Build theme palette ───────────────────────────────────

    QVector<int> base, baseAlt, hover, paused, playing;
    if (isDark) {
        base = adjustBrightness(primaryRgb, 0.15);
        baseAlt = adjustBrightness(primaryRgb, 0.22);
        hover = adjustBrightness(primaryRgb, 0.30);
        paused = adjustBrightness(primaryRgb, 0.25);
        playing = adjustBrightness(primaryRgb, 0.35);
    } else {
        base = adjustSaturation(adjustBrightness(primaryRgb, 2.5), 0.3);
        baseAlt = adjustBrightness(base, 0.92);
        hover = adjustBrightness(base, 0.88);
        paused = adjustBrightness(base, 0.85);
        playing = adjustBrightness(base, 0.80);
    }

    QVector<int> textPrimary = getReadableTextColor(base);
    QVector<int> textSecondary = getSecondaryTextColor(base);

    QVector<int> accentVis = ensureIconContrast(accent, base);
    QVector<int> accent2Vis = ensureIconContrast(accent2, base);
    QVector<int> accent3Vis = ensureIconContrast(accent3, base);
    QVector<int> accent4Vis = ensureIconContrast(accent4, base);
    QVector<int> navVis = ensureIconContrast(navColor, base);
    QVector<int> navVis2 = ensureIconContrast(navColor2, base);

    // ── Build JSON ────────────────────────────────────────────

    QJsonObject text;
    text[QStringLiteral("primary")] = rgbToHex(textPrimary);
    text[QStringLiteral("secondary")] = rgbToHex(textSecondary);

    QJsonObject states;
    states[QStringLiteral("hover")] = rgbToHex(hover);
    states[QStringLiteral("paused")] = rgbToHex(paused);
    states[QStringLiteral("playing")] = rgbToHex(playing);

    QJsonObject sliders;
    sliders[QStringLiteral("volume")] = rgbToHex(accentVis);
    sliders[QStringLiteral("media")] = rgbToHex(accent2Vis);
    sliders[QStringLiteral("settings")] = rgbToHex(accent3Vis);

    QJsonObject bottombar;
    bottombar[QStringLiteral("previous")] = rgbToHex(navVis);
    bottombar[QStringLiteral("play")] = rgbToHex(accentVis);
    bottombar[QStringLiteral("pause")] = rgbToHex(accentVis);
    bottombar[QStringLiteral("next")] = rgbToHex(navVis);
    bottombar[QStringLiteral("volume")] = rgbToHex(accent2Vis);
    bottombar[QStringLiteral("shuffle")] = rgbToHex(accent3Vis);
    bottombar[QStringLiteral("toggleShade")] = rgbToHex(hover);
    bottombar[QStringLiteral("homeButton")] = rgbToHex(accentVis);
    bottombar[QStringLiteral("obdButton")] = rgbToHex(accent4Vis);
    bottombar[QStringLiteral("mediaButton")] = rgbToHex(accent2Vis);
    bottombar[QStringLiteral("settingsButton")] = rgbToHex(accent3Vis);
    bottombar[QStringLiteral("sensorButton")] = rgbToHex(accentVis);
    bottombar[QStringLiteral("androidAutoButton")] = rgbToHex(navVis2);
    bottombar[QStringLiteral("phoneMirrorButton")] = rgbToHex(accent4Vis);

    QVector<int> mediaPlayVis = ensureIconContrast(adjustBrightness(accent, 1.1), base);
    QJsonObject mediaroom;
    mediaroom[QStringLiteral("previous")] = rgbToHex(navVis);
    mediaroom[QStringLiteral("play")] = rgbToHex(mediaPlayVis);
    mediaroom[QStringLiteral("pause")] = rgbToHex(mediaPlayVis);
    mediaroom[QStringLiteral("next")] = rgbToHex(navVis);
    mediaroom[QStringLiteral("left")] = rgbToHex(accent4Vis);
    mediaroom[QStringLiteral("right")] = rgbToHex(accent4Vis);
    mediaroom[QStringLiteral("shuffle")] = rgbToHex(accent3Vis);
    mediaroom[QStringLiteral("toggleShade")] = rgbToHex(paused);

    QJsonObject mainmenu;
    mainmenu[QStringLiteral("mediaContainer")] = rgbToHex(adjustBrightness(accent2Vis, 0.6));

    QJsonObject obd;
    obd[QStringLiteral("boxBackground")] = rgbToHex(baseAlt);
    obd[QStringLiteral("barColor")] = rgbToHex(ensureIconContrast(accent4, baseAlt));
    obd[QStringLiteral("labelColor")] = rgbToHex(getSecondaryTextColor(baseAlt));
    obd[QStringLiteral("valueColor")] = rgbToHex(getReadableTextColor(baseAlt));

    QJsonObject theme;
    theme[QStringLiteral("base")] = rgbToHex(base);
    theme[QStringLiteral("baseAlt")] = rgbToHex(baseAlt);
    theme[QStringLiteral("accent")] = rgbToHex(accentVis);
    theme[QStringLiteral("text")] = text;
    theme[QStringLiteral("states")] = states;
    theme[QStringLiteral("sliders")] = sliders;
    theme[QStringLiteral("bottombar")] = bottombar;
    theme[QStringLiteral("mediaroom")] = mediaroom;
    theme[QStringLiteral("mainmenu")] = mainmenu;
    theme[QStringLiteral("obd")] = obd;

    return QString::fromUtf8(QJsonDocument(theme).toJson(QJsonDocument::Compact));
}

// ─── Extract colors from album art (public slot) ───────────────────

void MediaManager::extract_colors_from_album_art(const QString &filename)
{
    qCDebug(lcMedia) << "[AlbumArtCapture] extract_colors_from_album_art called with:" << filename;

    const QString artUrl = get_album_art(filename);
    if (artUrl.isEmpty()) {
        qCDebug(lcMedia) << "[AlbumArtCapture] No album art found for:" << filename;
        return;
    }

    const QString imagePath = QUrl(artUrl).toLocalFile();
    if (imagePath.isEmpty() || !QFile::exists(imagePath)) {
        qCDebug(lcMedia) << "[AlbumArtCapture] Album art file not found:" << imagePath;
        return;
    }

    // NowPlaying can ask twice for one file within moments (a theme switch
    // right after a track start); one extraction is enough. A "Save as Theme"
    // within 2 s of a track change is skipped too: those colours are fresh.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (filename == m_lastColorFile && now - m_lastColorMs < 2000)
        return;
    m_lastColorFile = filename;
    m_lastColorMs = now;
    extractColorsFrom(imagePath, filename);
}

void MediaManager::extract_colors_from_image(const QString &imagePath)
{
    const QString path = imagePath.startsWith(QStringLiteral("file:")) ? QUrl(imagePath).toLocalFile() : imagePath;
    if (path.isEmpty() || !QFile::exists(path))
        return;
    m_lastColorFile.clear();   // a local track asked for next is extracted again
    extractColorsFrom(path, path);
}

void MediaManager::extractColorsFrom(const QString &imagePath, const QString &filename)
{
    // k-means over the cover runs on a worker; a newer request supersedes
    // this one so a fast skip through tracks applies only the last theme.
    const int job = ++m_colorJob;
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, job, filename]() {
        watcher->deleteLater();
        if (job != m_colorJob)
            return;
        _apply_album_colors(watcher->result(), filename);
    });
    const QFuture<QString> work = QtConcurrent::run([this, imagePath]() { return _extract_album_colors(imagePath); });
    _track(QFuture<void>(work));
    watcher->setFuture(work);
}

void MediaManager::_apply_album_colors(const QString &themeJson, const QString &filename)
{
    if (themeJson.isEmpty())
        return;
    if (m_settingsManager) {
        m_settingsManager->set_album_art_colors(themeJson);
        qCDebug(lcMedia) << "[AlbumArtCapture] Called set_album_art_colors for:" << filename;
    } else {
        emit albumColorsExtracted(themeJson);
        qCDebug(lcMedia) << "[AlbumArtCapture] Emitted via mediaManager for:" << filename;
    }
}

// ─── Media file listing ────────────────────────────────────────────

QStringList MediaManager::get_media_files(bool emitSignal)
{
    QStringList files;
    QDir dir(m_mediaDir);
    if (!dir.exists())
        return files;

    const QFileInfoList entries = dir.entryInfoList(QDir::Files);
    for (const QFileInfo &fi : entries) {
        if (hasAudioExtension(fi.fileName()))
            files.append(fi.fileName());
    }

    if (emitSignal)
        emit mediaListChanged(files);

    return files;
}

// ─── Metadata getters ──────────────────────────────────────────────

// For the per-row getters (the song list asks for every visible row): true
// when the track's tags are in the cache. While the background pass is
// reading this playlist they are not read here as well: the row gets its
// placeholder, and the tags when the pass reports (totalDurationChanged).
// Opening the file here, tags and cover, was a stall per row on a cold
// library, with the pass reading the same files at the same time.
bool MediaManager::_row_metadata(const QString &filename)
{
    if (m_metadataCache.contains(filename))
        return true;
#ifdef OCTAVE_TAGLIB
    if (m_warmRunning && m_warmFiles.contains(filename)) {
        const QJsonValue stored = m_metaStore.value(filename);
        if (stored.isObject()) {
            // Known from an earlier run: one stat to check it is the same file
            const QString filePath = _get_file_path(filename);
            MediaMetadata meta;
            if (!filePath.isEmpty() && _meta_from_store(filename, filePath, &meta)) {
                m_metadataCache.insert(filename, meta);
                return true;
            }
        }
        return false;
    }
#endif
    _cache_metadata(filename);
    return m_metadataCache.contains(filename);
}

QString MediaManager::get_formatted_duration(const QString &filename)
{
    if (!_row_metadata(filename))
        return QStringLiteral("0:00");

    int secs = m_metadataCache[filename].durationSeconds;
    int m = secs / 60;
    int s = secs % 60;
    QString formatted = QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QLatin1Char('0'));
    emit durationFormatChanged(formatted);
    return formatted;
}

QString MediaManager::get_band(const QString &filename)
{
    return _row_metadata(filename) ? m_metadataCache[filename].artist : QStringLiteral("Unknown Artist");
}

QString MediaManager::get_album(const QString &filename)
{
    return _row_metadata(filename) ? m_metadataCache[filename].album : QStringLiteral("Unknown Album");
}

// ─── Current file / peek ───────────────────────────────────────────

QString MediaManager::get_current_file()
{
    // Initialize playlist if empty
    if (m_currentPlaylist.isEmpty()) {
        QStringList files = _get_current_playlist_files();
        if (!files.isEmpty()) {
            sortByName(files);
            m_currentPlaylist = files;
            m_currentIndex = 0;
            return m_currentPlaylist.first();
        }
    }

    if (m_currentIndex >= 0 && m_currentIndex < m_currentPlaylist.size())
        return m_currentPlaylist[m_currentIndex];

    // Fallback
    QStringList files = _get_current_playlist_files();
    if (!files.isEmpty()) {
        sortByName(files);
        m_currentPlaylist = files;
        m_currentIndex = 0;
        return m_currentPlaylist.first();
    }

    return {};
}

QString MediaManager::get_next_track_name()
{
    if (m_currentPlaylist.isEmpty())
        return {};
    int next = (m_currentIndex + 1) % m_currentPlaylist.size();
    return m_currentPlaylist[next];
}

QString MediaManager::get_previous_track_name()
{
    if (m_currentPlaylist.isEmpty())
        return {};
    int prev = (m_currentIndex - 1 + m_currentPlaylist.size()) % m_currentPlaylist.size();
    return m_currentPlaylist[prev];
}

QString MediaManager::get_next_track_album_art()
{
    const QString next = get_next_track_name();
    return next.isEmpty() ? QString() : get_album_art(next);
}

QString MediaManager::get_previous_track_album_art()
{
    const QString prev = get_previous_track_name();
    return prev.isEmpty() ? QString() : get_album_art(prev);
}

QStringList MediaManager::get_neighbor_album_arts()
{
    const QString prev = get_previous_track_name();
    const QString next = get_next_track_name();
    return {
        prev.isEmpty() ? QString() : get_album_art(prev),
        next.isEmpty() ? QString() : get_album_art(next)
    };
}

// ─── Playback control ──────────────────────────────────────────────

void MediaManager::play_file(const QString &filename)
{
    qCInfo(lcMedia) << "play_file called with:" << filename;
    // Initialize current_playlist if needed
    if (m_currentPlaylist.isEmpty()) {
        QStringList files = _get_current_playlist_files();
        if (m_shuffle) {
            m_currentPlaylist = _shuffle_playlist();
        } else {
            sortByName(files);
            m_currentPlaylist = files;
        }
    }

    if (m_currentPlaylist.isEmpty()) {
        qCInfo(lcMedia) << "No media files available to play";
        return;
    }

    // Find the file in the playlist
    QString fileToPlay = filename;
    int idx = m_currentPlaylist.indexOf(filename);
    if (idx >= 0) {
        m_currentIndex = idx;
    } else if (!m_shuffle) {
        // Rebuild alphabetical playlist
        QStringList files = _get_current_playlist_files();
        sortByName(files);
        m_currentPlaylist = files;
        idx = m_currentPlaylist.indexOf(filename);
        if (idx >= 0) {
            m_currentIndex = idx;
        } else {
            fileToPlay = m_currentPlaylist.isEmpty() ? QString() : m_currentPlaylist.first();
            m_currentIndex = 0;
        }
    } else {
        m_currentIndex = 0;
        fileToPlay = m_currentPlaylist.isEmpty() ? QString() : m_currentPlaylist.first();
    }

    if (fileToPlay.isEmpty())
        return;

    // Play the file
    const QString filePath = _get_file_path(fileToPlay);
    if (filePath.isEmpty() || !QFile::exists(filePath)) {
        // Deleted/moved since the last scan (or an unmounted USB stick):
        // handle it like any unplayable track so playback moves on, or stops
        // cleanly once kMaxConsecutiveBadTracks are missing in a row.
        qCWarning(lcMedia) << "File not found, skipping:" << filePath;
        _skip_bad_track(true);
        return;
    }

    m_player->setSource(sourceUrl(filePath));
    m_player->play();
    m_isPlaying = true;
    m_isPaused = false;

    // Restore mute state
    if (m_isMuted)
        m_audioOutput->setVolume(0.0f);

    emit playStateChanged(true);
    _emit_metadata(fileToPlay);
    emit currentMediaChanged(fileToPlay);
    get_formatted_duration(fileToPlay);

    // Schedule pre-cache for neighbors
    m_precacheTimer.start();

    qCInfo(lcMedia) << "Now playing:" << fileToPlay
                     << "from" << (m_shuffle ? "shuffled" : "alphabetical")
                     << "playlist at position" << m_currentIndex;
}

void MediaManager::next_track()
{
    OCTAVE_PERF_SCOPE("media.next_track");
    if (m_currentPlaylist.isEmpty()) {
        QStringList files = _get_current_playlist_files();
        sortByName(files);
        m_currentPlaylist = files;
    }

    if (m_currentPlaylist.isEmpty()) {
        qCInfo(lcMedia) << "No media files available";
        return;
    }

    m_currentIndex = (m_currentIndex + 1) % m_currentPlaylist.size();
    play_file(m_currentPlaylist[m_currentIndex]);
    m_saveStateTimer.start(); // debounced save
}

void MediaManager::previous_track()
{
    OCTAVE_PERF_SCOPE("media.previous_track");
    if (m_currentPlaylist.isEmpty()) {
        QStringList files = _get_current_playlist_files();
        sortByName(files);
        m_currentPlaylist = files;
    }

    if (m_currentPlaylist.isEmpty()) {
        qCInfo(lcMedia) << "No media files available";
        return;
    }

    m_currentIndex = (m_currentIndex - 1 + m_currentPlaylist.size()) % m_currentPlaylist.size();
    play_file(m_currentPlaylist[m_currentIndex]);
    m_saveStateTimer.start(); // debounced save
}

void MediaManager::pause()
{
    m_player->pause();
    m_pausedSince.start();
    m_isPaused = true;
    m_isPlaying = false;
    emit playStateChanged(false);
    _save_playback_state_debounced();
}

void MediaManager::toggle_play()
{
    // Handle case when no source is set
    if (!m_player->source().isValid()) {
        const QString currentFile = get_current_file();
        if (!currentFile.isEmpty()) {
            play_file(currentFile);
            return;
        }
    }

    if (m_isPlaying) {
        m_player->pause();
        m_pausedSince.start();
        m_isPaused = true;
        m_isPlaying = false;
        _save_playback_state_debounced();
    } else {
        // Check if player is in a bad state before resuming
        QMediaPlayer::MediaStatus ms = m_player->mediaStatus();
        if (ms == QMediaPlayer::InvalidMedia
            || ms == QMediaPlayer::NoMedia
            || ms == QMediaPlayer::StalledMedia) {
            qCWarning(lcMedia) << "Player in bad state on resume:" << ms << "- recovering";
            _attempt_playback_recovery(true);
            return;
        }

        const qint64 pausedFor = m_pausedSince.isValid() ? m_pausedSince.elapsed() : 0;
        m_pausedSince.invalidate();
        const QString currentFile = get_current_file();
        const QString filePath = currentFile.isEmpty() ? QString() : _get_file_path(currentFile);
        const bool reseated = pausedFor >= kLongPauseMs && !filePath.isEmpty() && QFile::exists(filePath);
        if (reseated) {
            qCInfo(lcMedia) << "Resuming after a" << pausedFor / 1000 << "s pause: reloading the track";
            _reseat_source(filePath, _player_position());
        }
        m_player->play();
        m_isPaused = false;
        m_isPlaying = true;

        if (reseated) {
            // Still loading, so not PlayingState yet; a load failure reaches
            // _handle_media_status / _handle_player_error.
            if (m_isMuted)
                m_audioOutput->setVolume(0.0f);
            emit playStateChanged(true);
            return;
        }

        // Verify player started
        if (!_player_playing()) {
            qCWarning(lcMedia) << "Player did not start - recovering";
            _attempt_playback_recovery(true);
            return;
        }

        // Restore mute state
        if (m_isMuted)
            m_audioOutput->setVolume(0.0f);
    }
    emit playStateChanged(m_isPlaying);
}

// ─── State getters ─────────────────────────────────────────────────

bool MediaManager::is_playing() { return m_isPlaying; }
bool MediaManager::is_paused() { return m_isPaused; }
float MediaManager::get_duration() { return static_cast<float>(m_player->duration()); }
float MediaManager::get_position() { return static_cast<float>(_player_position()); }
void MediaManager::set_position(int positionMs) { m_player->setPosition(positionMs); }

// ─── Mute ──────────────────────────────────────────────────────────

void MediaManager::setMuted(bool muted)
{
    if (muted == m_isMuted)
        return;
    m_isMuted = muted;
    applyOutputVolume();
    qCInfo(lcMedia) << "Muted:" << m_isMuted;
}

bool MediaManager::is_muted() { return m_isMuted; }

// ─── Volume ────────────────────────────────────────────────────────

void MediaManager::setVolume(float volume)
{
    volume = qBound(0.0f, volume, 1.0f);
    m_volume = volume;
    applyOutputVolume();
    emit volumeChanged(volume);
}

void MediaManager::setDucking(float factor)
{
    factor = qBound(0.0f, factor, 1.0f);
    if (qFuzzyCompare(factor, m_duckTarget))
        return;
    const bool ducking = factor < m_duckTarget;
    m_duckTarget = factor;
    m_duckAnim.stop();
    m_duckAnim.setStartValue(m_duckCurrent);
    m_duckAnim.setEndValue(factor);
    m_duckAnim.setDuration(ducking ? 80 : 500);
    m_duckAnim.start();
}

void MediaManager::applyOutputVolume()
{
    const float level = m_isMuted ? 0.0f : m_volume * m_duckCurrent;
    m_audioOutput->setVolume(level);
#ifdef OCTAVE_WASM
    WebMusicLibrary::setPlayerVolume(level);
#endif
}

float MediaManager::getVolume()
{
    // The user's volume, not the (possibly ducked or muted) output level
    return m_volume;
}

// ─── Shuffle ───────────────────────────────────────────────────────

QStringList MediaManager::_shuffle_playlist()
{
    QStringList files = _get_current_playlist_files();
    if (files.isEmpty())
        files = get_media_files(false);
    if (files.isEmpty())
        return {};

    // Use a random device for shuffling
    std::random_device rd;
    std::mt19937 rng(rd());
    std::shuffle(files.begin(), files.end(), rng);
    return files;
}

void MediaManager::toggle_shuffle()
{
    m_shuffle = !m_shuffle;

    const QString currentSong = get_current_file();
    QStringList files = _get_current_playlist_files();

    if (m_shuffle) {
        if (m_originalFiles.isEmpty())
            m_originalFiles = files;

        QStringList shuffled = files;
        std::random_device rd;
        std::mt19937 rng(rd());
        std::shuffle(shuffled.begin(), shuffled.end(), rng);

        // Move current song to front
        int idx = shuffled.indexOf(currentSong);
        if (idx > 0)
            shuffled.swapItemsAt(0, idx);

        m_currentPlaylist = shuffled;
        m_currentIndex = 0;
        qCInfo(lcMedia) << "Shuffle enabled for" << m_currentPlaylistName;
    } else {
        sortByName(files);

        if (!currentSong.isEmpty()) {
            int idx = files.indexOf(currentSong);
            if (idx >= 0) {
                m_currentIndex = idx;
            } else {
                m_currentIndex = 0;
            }
        } else {
            m_currentIndex = 0;
        }
        m_currentPlaylist = files;
        m_originalFiles.clear();
        qCInfo(lcMedia) << "Shuffle disabled for" << m_currentPlaylistName;
    }

    emit shuffleStateChanged(m_shuffle);

    if (m_settingsManager)
        m_settingsManager->save_last_shuffle_state(m_shuffle);

    emit mediaListChanged(m_currentPlaylist);
}

bool MediaManager::is_shuffled() { return m_shuffle; }

// ─── Playlist helpers ──────────────────────────────────────────────

QStringList MediaManager::_get_current_playlist_files()
{
    if (!m_currentPlaylistName.isEmpty() && m_playlists.contains(m_currentPlaylistName))
        return m_playlists[m_currentPlaylistName].files;
    return m_currentPlaylist;
}

// ─── Library scanning ──────────────────────────────────────────────

void MediaManager::scan_library(bool resetDisplayNames)
{
    if (m_scanInProgress) {
        qCInfo(lcMedia) << "scan_library: already in progress, skipping";
        return;
    }

    if (m_libraryRoot.isEmpty() || !QDir(m_libraryRoot).exists()) {
        emit scanProgress(QStringLiteral("[ERROR] Library path not set or doesn't exist"));
        return;
    }

    m_scanInProgress = true;
    _scan_library_inner(resetDisplayNames);
    m_scanInProgress = false;
}

void MediaManager::_scan_library_inner(bool resetDisplayNames)
{
    emit scanProgress(QStringLiteral("[SCAN] Starting library scan..."));
    emit scanProgress(QStringLiteral("[PATH] ") + m_libraryRoot);
    qCInfo(lcMedia) << "Scanning library at:" << m_libraryRoot;

    const QString previousPlaylist = m_currentPlaylistName;

    // Clear existing caches
    m_playlists.clear();
    m_playlistNames.clear();
    _clear_metadata_cache();
    m_albumArtCache.clear();
    m_accessCount.clear();
    m_allMusicFilePaths.clear();
    m_isAllMusicActive = false;
    if (resetDisplayNames) {
        m_displayNames.clear();
        _save_display_names();
    }
    invalidate_stats_cache();
    emit scanProgress(QStringLiteral("[CLEAR] Caches cleared"));

    QStringList allMusicFiles;

    // Check root-level audio files (goes to "Unsorted")
    emit scanProgress(QStringLiteral("[SCAN] Checking root folder for MP3s..."));
    QStringList rootMp3s;
    {
        QDir rootDir(m_libraryRoot);
        const QFileInfoList entries = rootDir.entryInfoList(QDir::Files);
        for (const QFileInfo &fi : entries) {
            if (hasAudioExtension(fi.fileName())) {
                rootMp3s.append(fi.fileName());
                m_allMusicFilePaths.insert(fi.fileName(), m_libraryRoot);
                allMusicFiles.append(fi.fileName());
            }
        }
    }

    if (!rootMp3s.isEmpty()) {
        PlaylistInfo info;
        info.name = QStringLiteral("Unsorted");
        info.path = m_libraryRoot;
        info.files = rootMp3s;
        info.songCount = rootMp3s.size();
        m_playlists.insert(QStringLiteral("Unsorted"), info);
        m_playlistNames.append(QStringLiteral("Unsorted"));
        emit scanProgress(QStringLiteral("[FOUND] 'Unsorted' - %1 songs").arg(rootMp3s.size()));
    }

    // Scan subfolders
    emit scanProgress(QStringLiteral("[SCAN] Scanning subfolders..."));
    {
        QDir rootDir(m_libraryRoot);
        const QStringList subfolders = rootDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        emit scanProgress(QStringLiteral("[INFO] Found %1 subfolders to scan").arg(subfolders.size()));

        for (const QString &item : subfolders) {
            if (item.startsWith(QLatin1Char('.')))
                continue; // skip hidden

            const QString subfolderPath = m_libraryRoot + QDir::separator() + item;
            QStringList mp3Files;

            QDir subDir(subfolderPath);
            const QFileInfoList entries = subDir.entryInfoList(QDir::Files);
            for (const QFileInfo &fi : entries) {
                if (hasAudioExtension(fi.fileName())) {
                    mp3Files.append(fi.fileName());
                    // Handle duplicate filenames for All Music
                    QString uniqueName = fi.fileName();
                    if (m_allMusicFilePaths.contains(fi.fileName())) {
                        uniqueName = item + QStringLiteral(" - ") + fi.fileName();
                    }
                    m_allMusicFilePaths.insert(uniqueName, subfolderPath);
                    allMusicFiles.append(uniqueName);
                }
            }

            // Include every subfolder (even empty ones)
            PlaylistInfo info;
            info.name = item;
            info.path = subfolderPath;
            info.files = mp3Files;
            info.songCount = mp3Files.size();
            m_playlists.insert(item, info);
            m_playlistNames.append(item);

            if (!mp3Files.isEmpty()) {
                emit scanProgress(QStringLiteral("[FOUND] '%1' - %2 songs").arg(item).arg(mp3Files.size()));
            } else {
                emit scanProgress(QStringLiteral("[FOUND] '%1' - empty playlist").arg(item));
            }
        }
    }

#ifdef Q_OS_ANDROID
    // Android: also scan the app's external-files "Music" directory (and its
    // immediate subfolders), the scoped-storage-safe place files can be put
    // without extra permissions (the music downloader used to write there).
    // Qt's library root is at /sdcard/Music, so we walk the app's own Music
    // dir here and merge its subfolder contents as extra playlists.
    {
        const QString appMusicRoot = OctaveAndroid::getAppMusicDir();
        qCInfo(lcMedia) << "Android secondary scan root:" << appMusicRoot;
        QDir rootDir(appMusicRoot);
        // Without All-files-access the library root *is* the app dir, so this
        // walk would find every file a second time and register it under a
        // "<folder> - <file>" alias — which then showed up as a duplicate
        // track titled "Downloads - - For No One" once the artist was stripped.
        if (QDir::cleanPath(appMusicRoot) == QDir::cleanPath(m_libraryRoot)) {
            qCInfo(lcMedia) << "Android secondary scan skipped: app dir is the library root";
        } else if (rootDir.exists()) {
            // Walk each subfolder as a playlist (Downloads, Unsorted, etc.)
            const QStringList subs = rootDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            qCInfo(lcMedia) << "Android secondary subfolders found:" << subs
                            << "(total entries:" << rootDir.entryList().size() << ")";
            for (const QString &sub : subs) {
                const QString subPath = rootDir.filePath(sub);
                QDir subDir(subPath);
                QStringList songs;
                for (const QFileInfo &fi : subDir.entryInfoList(QDir::Files)) {
                    if (hasAudioExtension(fi.fileName())) {
                        QString uniqueName = fi.fileName();
                        if (m_allMusicFilePaths.contains(fi.fileName())) {
                            uniqueName = sub + QStringLiteral(" - ") + fi.fileName();
                        }
                        songs.append(uniqueName);
                        m_allMusicFilePaths.insert(uniqueName, subPath);
                        allMusicFiles.append(uniqueName);
                    }
                }
                if (!songs.isEmpty()) {
                    // If the library root scan already found a playlist with
                    // this name (e.g. "Downloads"), MERGE the app-dir songs
                    // into it so the user sees one unified playlist. Each
                    // song tracks its own source path via m_allMusicFilePaths.
                    if (m_playlists.contains(sub)) {
                        PlaylistInfo &existing = m_playlists[sub];
                        existing.files.append(songs);
                        existing.songCount = existing.files.size();
                        qCInfo(lcMedia) << "Merged" << songs.size()
                                         << "app-dir songs into existing playlist:" << sub;
                        emit scanProgress(
                            QStringLiteral("[MERGED] '%1' +%2 from app dir")
                                .arg(sub).arg(songs.size()));
                    } else {
                        PlaylistInfo info;
                        info.name = sub;
                        info.path = subPath;
                        info.files = songs;
                        info.songCount = songs.size();
                        m_playlists.insert(sub, info);
                        m_playlistNames.append(sub);
                        qCInfo(lcMedia) << "Android playlist:" << sub
                                         << "at" << subPath
                                         << "songs:" << songs.size();
                        emit scanProgress(
                            QStringLiteral("[FOUND] '%1' (app dir) - %2 songs")
                                .arg(sub).arg(songs.size()));
                    }
                }
            }
        } else {
            qCInfo(lcMedia) << "Android secondary scan root does not exist:" << appMusicRoot;
        }
    }
#endif

    // Create "All Music" combined playlist
    if (!allMusicFiles.isEmpty()) {
        PlaylistInfo info;
        info.name = QStringLiteral("All Music");
        info.path = m_libraryRoot;
        info.files = allMusicFiles;
        info.songCount = allMusicFiles.size();
        info.isCombined = true;
        m_playlists.insert(QStringLiteral("All Music"), info);
        emit scanProgress(QStringLiteral("[FOUND] 'All Music' - %1 songs (combined)").arg(allMusicFiles.size()));
    }

    // Sort playlist names: "All Music" first, then "Unsorted", then alphabetical
    m_playlistNames.removeAll(QStringLiteral("Unsorted"));
    m_playlistNames.sort(Qt::CaseInsensitive);
    if (m_playlists.contains(QStringLiteral("Unsorted")))
        m_playlistNames.prepend(QStringLiteral("Unsorted"));
    if (m_playlists.contains(QStringLiteral("All Music")))
        m_playlistNames.prepend(QStringLiteral("All Music"));

    emit scanProgress(QStringLiteral("[DONE] Scan complete: %1 playlists, %2 total songs")
                          .arg(m_playlistNames.size())
                          .arg(allMusicFiles.size()));

    _auto_strip_display_names();

    // Re-select previous playlist if it still exists
    if (!previousPlaylist.isEmpty() && m_playlists.contains(previousPlaylist)) {
        QString previousFile;
        if (!m_currentPlaylist.isEmpty() && m_currentIndex >= 0 && m_currentIndex < m_currentPlaylist.size())
            previousFile = m_currentPlaylist[m_currentIndex];

        select_playlist(previousPlaylist);

        if (!previousFile.isEmpty()) {
            int idx = m_currentPlaylist.indexOf(previousFile);
            if (idx >= 0)
                m_currentIndex = idx;
        }
    }

    emit playlistsChanged();
}

void MediaManager::set_library_root(const QString &path)
{
    if (path.isEmpty())
        return;

    const QString normalized = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    QDir dir(normalized);
    if (dir.exists()) {
        m_libraryRoot = normalized;
        qCInfo(lcMedia) << "Library root set to:" << normalized;
        scan_library(false);

        if (!m_playlistNames.isEmpty())
            select_playlist(m_playlistNames.first());
    } else {
        qCInfo(lcMedia) << "Invalid library path:" << path;
    }
}

// ─── Playlist management ──────────────────────────────────────────

QStringList MediaManager::get_playlist_names()
{
    return m_playlistNames;
}

void MediaManager::select_playlist(const QString &name)
{
    if (!m_playlists.contains(name)) {
        qCInfo(lcMedia) << "Playlist not found:" << name;
        return;
    }

    qCInfo(lcMedia) << "Selecting playlist:" << name;

    m_currentPlaylistName = name;
    const PlaylistInfo &playlist = m_playlists[name];

    m_isAllMusicActive = playlist.isCombined;
    if (m_isAllMusicActive) {
        m_mediaDir = m_libraryRoot;
    } else {
        m_mediaDir = playlist.path;
    }

    if (m_shuffle) {
        // Keep shuffle when (re)selecting a playlist — a library rescan
        // re-selects the active one. Same as toggle_shuffle: a fresh shuffled
        // order with the loaded song first, if it is in this list.
        QString currentSong;
        if (m_currentIndex >= 0 && m_currentIndex < m_currentPlaylist.size())
            currentSong = m_currentPlaylist[m_currentIndex];
        QStringList shuffled = playlist.files;
        std::random_device rd;
        std::mt19937 rng(rd());
        std::shuffle(shuffled.begin(), shuffled.end(), rng);
        const int idx = currentSong.isEmpty() ? -1 : int(shuffled.indexOf(currentSong));
        if (idx > 0)
            shuffled.swapItemsAt(0, idx);
        m_originalFiles = playlist.files;
        m_currentPlaylist = shuffled;
    } else {
        QStringList sorted = playlist.files;
        sortByName(sorted);
        m_currentPlaylist = sorted;
    }
    m_currentIndex = 0;

    _clear_metadata_cache();

    invalidate_stats_cache();
    _calculate_all_stats();

    emit currentPlaylistChanged(name);
    emit mediaListChanged(m_currentPlaylist);
}

QString MediaManager::get_current_playlist_name()
{
    return m_currentPlaylistName;
}

QStringList MediaManager::get_current_song_list()
{
    return m_currentPlaylist;
}

// ─── File path helpers ─────────────────────────────────────────────

QString MediaManager::_get_file_path(const QString &filename)
{
    // Reject path traversal
    if (filename.contains(QStringLiteral("/.."))
        || filename.contains(QStringLiteral("\\.."))
        || filename.startsWith(QStringLiteral("../"))
        || filename.startsWith(QStringLiteral("..\\"))
        || filename == QStringLiteral("..")
        || filename.startsWith(QLatin1Char('/'))
        || filename.startsWith(QLatin1Char('\\'))) {
        qCInfo(lcMedia) << "Rejected potentially unsafe filename:" << filename;
        return {};
    }

    QString filePath;

    // Check _all_music_file_paths first
    if (m_allMusicFilePaths.contains(filename)) {
        const QString directory = m_allMusicFilePaths.value(filename);
        // Handle renamed files (prefixed with folder name for duplicates)
        if (filename.contains(QStringLiteral(" - "))
            && !QFile::exists(directory + QDir::separator() + filename)) {
            int dashPos = filename.indexOf(QStringLiteral(" - "));
            QString originalFilename = filename.mid(dashPos + 3);
            filePath = directory + QDir::separator() + originalFilename;
        } else {
            filePath = directory + QDir::separator() + filename;
        }
    } else {
        filePath = m_mediaDir + QDir::separator() + filename;
    }

    // Validate path is within library root. On Android we also accept the
    // app's external-files Music dir as a secondary valid root (the
    // scoped-storage-safe path scanned as extra playlists).
    if (!m_libraryRoot.isEmpty() && !_is_safe_path(m_libraryRoot, filePath)) {
#ifdef Q_OS_ANDROID
        const QString androidRoot = OctaveAndroid::getAppMusicDir();
        if (!androidRoot.isEmpty() && _is_safe_path(androidRoot, filePath)) {
            return filePath;
        }
#endif
        qCInfo(lcMedia) << "Path validation failed - file outside library:" << filePath;
        return {};
    }

    return filePath;
}

QString MediaManager::_get_original_filename(const QString &filename)
{
    if (filename.contains(QStringLiteral(" - ")) && m_allMusicFilePaths.contains(filename)) {
        int dashPos = filename.indexOf(QStringLiteral(" - "));
        if (dashPos >= 0) {
            QString potentialOriginal = filename.mid(dashPos + 3);
            if (m_allMusicFilePaths.contains(potentialOriginal))
                return potentialOriginal;
        }
    }
    return filename;
}

// ─── Song deletion ─────────────────────────────────────────────────

bool MediaManager::_is_loaded_track(const QString &filename) const
{
    return m_currentIndex >= 0 && m_currentIndex < m_currentPlaylist.size()
           && m_currentPlaylist[m_currentIndex] == filename;
}

void MediaManager::_stop_for_removal()
{
    m_player->stop();
    m_isPlaying = false;
    emit playStateChanged(false);
}

bool MediaManager::delete_song(const QString &filename)
{
    if (filename.isEmpty())
        return false;

    const QString filePath = _get_file_path(filename);
    if (filePath.isEmpty() || !QFile::exists(filePath))
        return false;

    // Stop if it is the loaded track (playing or paused) so the player
    // doesn't keep a handle on a file that is about to disappear
    if (_is_loaded_track(filename))
        _stop_for_removal();

    if (!QFile::remove(filePath)) {
        qCWarning(lcMedia) << "Failed to delete:" << filePath;
        return false;
    }

    qCInfo(lcMedia) << "Deleted song:" << filePath;

    if (m_displayNames.contains(filename)) {
        m_displayNames.remove(filename);
        _save_display_names();
    }

    scan_library(false);
    emit songDeleted(filename);
    return true;
}

// ─── Playlist creation / song move ─────────────────────────────────

bool MediaManager::create_playlist(const QString &name)
{
    if (name.trimmed().isEmpty())
        return false;

    const QString trimmed = name.trimmed();

    // Reject unsafe names
    if (trimmed.contains(QDir::separator()) || trimmed.contains(QLatin1Char('/'))
        || trimmed.contains(QLatin1Char('\\')) || trimmed.contains(QStringLiteral(".."))) {
        qCWarning(lcMedia) << "create_playlist: rejected unsafe name:" << trimmed;
        return false;
    }
    if (trimmed.startsWith(QLatin1Char('.')))
        return false;

    if (m_libraryRoot.isEmpty() || !QDir(m_libraryRoot).exists())
        return false;

    const QString folderPath = m_libraryRoot + QDir::separator() + trimmed;
    if (!_is_safe_path(m_libraryRoot, folderPath))
        return false;

    QDir dir(folderPath);
    if (dir.exists()) {
        // Reuse empty folder
        if (dir.entryList(QDir::NoDotAndDotDot | QDir::AllEntries).isEmpty()) {
            qCInfo(lcMedia) << "create_playlist: reusing empty folder:" << trimmed;
        } else {
            return false;
        }
    } else {
        if (!QDir().mkpath(folderPath)) {
            qCWarning(lcMedia) << "Failed to create playlist folder:" << trimmed;
            return false;
        }
        qCInfo(lcMedia) << "Created playlist folder:" << folderPath;
    }

    scan_library(false);
    return true;
}

bool MediaManager::move_song_to_playlist(const QString &filename, const QString &targetPlaylist)
{
    if (filename.isEmpty() || targetPlaylist.isEmpty())
        return false;

    const QString sourcePath = _get_file_path(filename);
    if (sourcePath.isEmpty() || !QFile::exists(sourcePath))
        return false;

    if (!m_playlists.contains(targetPlaylist))
        return false;

    const QString targetDir = m_playlists[targetPlaylist].path;
    if (!QDir(targetDir).exists())
        return false;

    if (!_is_safe_path(m_libraryRoot, sourcePath))
        return false;

    // Already in that folder (e.g. picked from "All Music") — a "move" would
    // only rename it to "name (1).mp3"
    if (QDir::cleanPath(QFileInfo(sourcePath).absolutePath())
        == QDir::cleanPath(QDir(targetDir).absolutePath())) {
        qCInfo(lcMedia) << "move_song_to_playlist: already in" << targetPlaylist;
        return false;
    }

    const QString originalName = _get_original_filename(filename);
    QString destPath = targetDir + QDir::separator() + originalName;

    if (!_is_safe_path(m_libraryRoot, destPath))
        return false;

    // Handle collision
    if (QFile::exists(destPath)) {
        QFileInfo fi(originalName);
        const QString base = fi.completeBaseName();
        const QString ext = fi.suffix();
        int counter = 1;
        while (QFile::exists(destPath)) {
            destPath = targetDir + QDir::separator()
                       + QStringLiteral("%1 (%2).%3").arg(base).arg(counter).arg(ext);
            ++counter;
        }
    }

    // Stop if it is the loaded track (playing or paused) so the player
    // doesn't keep a handle on a file that is about to disappear
    if (_is_loaded_track(filename))
        _stop_for_removal();

    if (!QFile::rename(sourcePath, destPath)) {
        qCWarning(lcMedia) << "Failed to move:" << sourcePath;
        return false;
    }

    qCInfo(lcMedia) << "Moved" << sourcePath << "->" << destPath;
    scan_library(false);
    return true;
}

QStringList MediaManager::get_movable_playlist_names()
{
    QStringList result;
    for (const QString &n : m_playlistNames) {
        if (n != QStringLiteral("All Music"))
            result.append(n);
    }
    return result;
}

// The playlist folder a song actually lives in, regardless of which playlist
// it is being viewed through ("All Music" spans every folder). Empty if unknown.
QString MediaManager::get_song_playlist_name(const QString &filename)
{
    const QString filePath = _get_file_path(filename);
    if (filePath.isEmpty())
        return {};

    const QString dir = QDir::cleanPath(QFileInfo(filePath).absolutePath());
    for (const QString &n : m_playlistNames) {
        const PlaylistInfo info = m_playlists.value(n);
        if (!info.isCombined && QDir::cleanPath(QDir(info.path).absolutePath()) == dir)
            return n;
    }
    return {};
}

bool MediaManager::delete_playlist(const QString &name)
{
    if (name.trimmed().isEmpty())
        return false;

    const QString trimmed = name.trimmed();

    if (trimmed == QStringLiteral("All Music") || trimmed == QStringLiteral("Unsorted"))
        return false;

    if (!m_playlists.contains(trimmed))
        return false;

    const QString folderPath = m_playlists[trimmed].path;
    if (folderPath.isEmpty() || !QDir(folderPath).exists())
        return false;

    if (!_is_safe_path(m_libraryRoot, folderPath))
        return false;

    if (m_currentPlaylistName == trimmed && m_isPlaying)
        _stop_for_removal();

    QDir dir(folderPath);
    if (!dir.removeRecursively()) {
        qCWarning(lcMedia) << "Failed to delete playlist:" << trimmed;
        return false;
    }

    qCInfo(lcMedia) << "Deleted playlist folder:" << folderPath;

    bool wasActive = (m_currentPlaylistName == trimmed);
    scan_library(false);

    if (wasActive && !m_playlistNames.isEmpty())
        select_playlist(m_playlistNames.first());

    return true;
}

// ─── Play by path ──────────────────────────────────────────────────

bool MediaManager::play_file_at_path(const QString &filePath)
{
    if (filePath.isEmpty() || !QFile::exists(filePath))
        return false;

    scan_library(false);

    QFileInfo fi(filePath);
    const QString fileDir = fi.canonicalPath();
    const QString filename = fi.fileName();

    // Prefer the playlist whose on-disk directory matches the file's directory.
    for (auto it = m_playlists.constBegin(); it != m_playlists.constEnd(); ++it) {
        if (it->isCombined)
            continue;
        const QString plDir = QFileInfo(it->path).canonicalFilePath();
        if (plDir == fileDir && it->files.contains(filename)) {
            select_playlist(it.key());
            play_file(filename);
            qCInfo(lcMedia) << "play_file_at_path: playing" << filename << "from" << it.key();
            return true;
        }
    }

    // Fallback: any playlist that lists the filename, regardless of its
    // configured path. Handles the Android dual-root case where "Downloads"
    // is merged from /sdcard/Music/Downloads (the playlist's stored path)
    // AND the app-external files/Music/Downloads (where the files actually
    // live). Without this, play_file_at_path fails for those songs on
    // Android.
    for (auto it = m_playlists.constBegin(); it != m_playlists.constEnd(); ++it) {
        if (it->isCombined)
            continue;
        if (it->files.contains(filename)) {
            select_playlist(it.key());
            play_file(filename);
            qCInfo(lcMedia) << "play_file_at_path: playing" << filename
                            << "from" << it.key() << "(filename-only match)";
            return true;
        }
    }

    qCWarning(lcMedia) << "play_file_at_path: no playlist contains" << filePath;
    return false;
}

QString MediaManager::get_song_file_path(const QString &filename)
{
    const QString path = _get_file_path(filename);
    return path.isEmpty() ? QString() : path;
}

QString MediaManager::get_full_file_path(const QString &filename)
{
    const QString path = _get_file_path(filename);
    return (!path.isEmpty() && QFile::exists(path)) ? path : QString();
}

// ─── Display names ─────────────────────────────────────────────────

void MediaManager::_load_display_names()
{
    QFile file(m_displayNamesPath);
    if (!file.exists())
        return;
    if (!file.open(QIODevice::ReadOnly)) {
        qCWarning(lcMedia) << "Failed to open display names file:" << m_displayNamesPath;
        return;
    }

    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    file.close();

    if (err.error != QJsonParseError::NoError) {
        qCWarning(lcMedia) << "Display names JSON parse error:" << err.errorString();
        return;
    }

    const QJsonObject obj = doc.object();
    for (auto it = obj.constBegin(); it != obj.constEnd(); ++it)
        m_displayNames.insert(it.key(), it.value().toString());

    qCInfo(lcMedia) << "Loaded" << m_displayNames.size() << "display names";
}

void MediaManager::_save_display_names()
{
    QJsonObject obj;
    for (auto it = m_displayNames.constBegin(); it != m_displayNames.constEnd(); ++it)
        obj.insert(it.key(), it.value());

    // QSaveFile (temp + fsync + rename) so a power cut can't truncate it
    const QByteArray data = QJsonDocument(obj).toJson(QJsonDocument::Indented);
    QSaveFile file(m_displayNamesPath);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
        qCWarning(lcMedia) << "Failed to save display names:" << m_displayNamesPath << file.errorString();
        return;
    }
    m_displayNamesChanged = false;
    qCInfo(lcMedia) << "Saved" << m_displayNames.size() << "display names";
}

QString MediaManager::_strip_single_filename(const QString &filename)
{
    QString name = filename;

    // Strip known audio extensions
    for (const QString &ext : s_audioExtensions) {
        if (name.toLower().endsWith(ext)) {
            name.chop(ext.size());
            break;
        }
    }

    const QString originalName = name;

    // Get artist from metadata to remove from filename
    _cache_metadata(filename);
    if (m_metadataCache.contains(filename)) {
        const QString &artist = m_metadataCache[filename].artist;
        if (!artist.isEmpty() && artist != QStringLiteral("Unknown Artist")) {
            // Split on / and ; for multiple artists
            static QRegularExpression splitRe(QStringLiteral("[/;]"));
            const QStringList parts = artist.split(splitRe);
            for (const QString &a : parts) {
                const QString trimmed = a.trimmed();
                if (!trimmed.isEmpty()) {
                    name.replace(trimmed, QString(), Qt::CaseInsensitive);
                }
            }
        }
    }

    name.replace(QLatin1Char('_'), QLatin1Char(' '));
    name.replace(s_trackNumRe, QString());
    name.replace(s_junkRe, QString());

    // Clean up leftover separators
    static QRegularExpression sepClean1(QStringLiteral("[,\\s]+-[,\\s]+"));
    static QRegularExpression sepClean2(QStringLiteral(",\\s*,"));
    static QRegularExpression sepClean3(QStringLiteral("\\s{2,}"));
    static QRegularExpression sepClean4(QStringLiteral("-{2,}"));
    static QRegularExpression sepClean5(QStringLiteral("\\.{2,}"));
    static QRegularExpression emptyParens(QStringLiteral("\\(\\s*\\)"));
    static QRegularExpression emptyBrackets(QStringLiteral("\\[\\s*\\]"));
    static QRegularExpression trimChars(QStringLiteral("^[ \\-.,]+|[ \\-.,]+$"));

    name.replace(sepClean1, QStringLiteral(" - "));
    name.replace(sepClean2, QStringLiteral(","));
    name.replace(sepClean3, QStringLiteral(" "));
    name.replace(sepClean4, QStringLiteral("-"));
    name.replace(sepClean5, QStringLiteral("."));
    name.replace(trimChars, QString());
    name.replace(emptyParens, QString());
    name.replace(emptyBrackets, QString());
    name = name.trimmed();

    if (!name.isEmpty() && name != originalName)
        return name;
    return {};
}

QStringList MediaManager::_library_files() const
{
    QStringList files;
    QSet<QString> seen;
    for (auto it = m_playlists.constBegin(); it != m_playlists.constEnd(); ++it) {
        if (it->isCombined)
            continue;
        for (const QString &f : it->files) {
            if (!seen.contains(f)) {
                seen.insert(f);
                files.append(f);
            }
        }
    }
    return files;
}

void MediaManager::_auto_strip_display_names()
{
    m_namesPending.clear();
    if (m_libraryRoot.isEmpty() || !QDir(m_libraryRoot).exists())
        return;

    int named = 0;
    const QStringList allFiles = _library_files();
    for (const QString &filename : allFiles) {
        if (m_displayNames.contains(filename))
            continue;
#ifdef OCTAVE_TAGLIB
        // The artist is needed, and a new library's files are not opened
        // here: the scan runs on the UI thread. The background tag pass
        // names each one as its tags arrive (_warm_metadata)
        MediaMetadata stored;
        const QString filePath = m_metaStore.contains(filename) ? _get_file_path(filename) : QString();
        if (!m_metadataCache.contains(filename)) {
            if (filePath.isEmpty() || !_meta_from_store(filename, filePath, &stored)) {
                m_namesPending.insert(filename);
                continue;
            }
            m_metadataCache.insert(filename, stored);
        }
#endif
        _tidy_name(filename);
        ++named;
    }
    if (named > 0 || !m_namesPending.isEmpty())
        qCInfo(lcMedia) << "Song names:" << named << "worked out," << m_namesPending.size() << "wait for their tags, of"
                        << allFiles.size();
    _save_display_names_if_changed();
}

// The name a song is shown by, remembered: tidied, or as it is when there is
// nothing to tidy (or every start would look at the file and its name again)
void MediaManager::_tidy_name(const QString &filename)
{
    m_namesPending.remove(filename);
    const QString cleaned = _strip_single_filename(filename);
    m_displayNames.insert(filename, cleaned.isEmpty() ? get_display_name(filename) : cleaned);
    m_displayNamesChanged = true;
}

void MediaManager::_save_display_names_if_changed()
{
    if (m_displayNamesChanged)
        _save_display_names();
}

void MediaManager::strip_filenames()
{
    if (m_libraryRoot.isEmpty() || !QDir(m_libraryRoot).exists()) {
        emit scanProgress(QStringLiteral("[ERROR] Library path not set or doesn't exist"));
        return;
    }

    emit scanProgress(QStringLiteral("[STRIP] Starting filename cleanup..."));

    int changed = 0;
    const QStringList allFiles = _library_files();
    if (allFiles.isEmpty()) {
        emit scanProgress(QStringLiteral("[STRIP] No MP3 files found in library"));
        return;
    }

    for (const QString &filename : allFiles) {
        const QString cleaned = _strip_single_filename(filename);
        if (!cleaned.isEmpty()) {
            m_displayNames.insert(filename, cleaned);
            // Construct original name for the progress message
            QString original = filename;
            for (const QString &ext : s_audioExtensions) {
                if (original.toLower().endsWith(ext)) {
                    original.chop(ext.size());
                    break;
                }
            }
            emit scanProgress(QStringLiteral("[STRIP] \"%1\" -> \"%2\"").arg(original, cleaned));
            ++changed;
        }
    }

    _save_display_names();
    emit scanProgress(QStringLiteral("[DONE] Stripped %1 of %2 filenames").arg(changed).arg(allFiles.size()));
    emit mediaListChanged(m_currentPlaylist);
}

QString MediaManager::get_display_name(const QString &filename)
{
    if (m_displayNames.contains(filename))
        return m_displayNames.value(filename);
    if (m_namesPending.contains(filename) && m_metadataCache.contains(filename)) {
        // Its tags came another way (it is the song that plays)
        _tidy_name(filename);
        return m_displayNames.value(filename);
    }
    // Fallback: strip any recognised audio extension
    QString name = filename;
    const QString lower = name.toLower();
    for (const QString &ext : s_audioExtensions) {
        if (lower.endsWith(ext)) {
            name.chop(ext.size());
            break;
        }
    }
    return name;
}

// ─── Statistics ────────────────────────────────────────────────────

void MediaManager::invalidate_stats_cache()
{
    m_statsCache.isValid = false;
}

void MediaManager::_clear_metadata_cache()
{
    m_metadataCache.clear();
    // The pass under way was reading for the list (and the paths) that just
    // went: its results are ignored and it stops at the next file
    if (m_warmCancel)
        m_warmCancel->store(true);
    m_warmCancel.reset();
    ++m_warmGeneration;
    m_warmRunning = false;
    m_warmFiles.clear();
}

void MediaManager::_calculate_all_stats()
{
    if (m_statsCache.isValid)
        return;

    const QStringList files = _get_current_playlist_files();
#ifdef OCTAVE_TAGLIB
    // Tags not known yet are read on a worker, never here: this is reached
    // from QML bindings (get_total_duration ...) and from select_playlist,
    // and a first visit to a few thousand tracks used to freeze the screen
    // while every file was opened. The values so far are returned now; the
    // three *Changed signals carry the real ones when the pass is done.
    for (const QString &filename : files) {
        if (!m_metadataCache.contains(filename)) {
            _warm_metadata(files);
            return;
        }
    }
#else
    // Mobile reads tags through the platform (cheap); keep it on this thread
    for (const QString &filename : files)
        _cache_metadata(filename);
#endif
    _finish_stats(files);
}

void MediaManager::_finish_stats(const QStringList &files)
{
    qint64 totalMs = 0;
    QSet<QString> albums;
    QSet<QString> artists;

    for (const QString &filename : files) {
        const auto it = m_metadataCache.constFind(filename);
        if (it == m_metadataCache.constEnd())
            continue;   // no such file any more, or outside the library
        const MediaMetadata &meta = *it;
        totalMs += static_cast<qint64>(meta.durationSeconds) * 1000;
        if (!meta.album.isEmpty() && meta.album != QStringLiteral("Unknown Album"))
            albums.insert(meta.album);
        if (!meta.artist.isEmpty() && meta.artist != QStringLiteral("Unknown Artist"))
            artists.insert(meta.artist);
    }

    m_statsCache.totalDurationMs = totalMs;
    m_statsCache.totalDurationFormatted = _format_duration(totalMs);
    m_statsCache.albumCount = albums.size();
    m_statsCache.artistCount = artists.size();
    m_statsCache.isValid = true;

    emit totalDurationChanged(m_statsCache.totalDurationFormatted);
    emit albumCountChanged(m_statsCache.albumCount);
    emit artistCountChanged(m_statsCache.artistCount);
}

void MediaManager::_warm_metadata(const QStringList &files)
{
#ifndef OCTAVE_TAGLIB
    for (const QString &filename : files)
        _cache_metadata(filename);
    _finish_stats(files);
#else
    if (m_warmRunning && m_warmFiles == files)
        return;   // already reading for this list
    if (m_warmCancel)
        m_warmCancel->store(true);
    const int generation = ++m_warmGeneration;
    const auto cancel = std::make_shared<std::atomic_bool>(false);
    m_warmCancel = cancel;
    m_warmFiles = files;
    m_warmRunning = true;

    // What the worker needs, taken here: it touches no member
    struct Job {
        QString filename, filePath, baseName;
        bool hasStored = false;
        QJsonObject stored;   // the tag store's entry, checked against the file there
    };
    struct Result {
        QString filename;
        MediaMetadata meta;
        bool exists = false;
        bool fromStore = false;
        bool hadStored = false;
        qint64 size = 0;
        qint64 mtime = 0;
    };
    QList<Job> jobs;
    for (const QString &filename : files) {
        if (m_metadataCache.contains(filename))
            continue;
        const QString filePath = _get_file_path(filename);
        if (filePath.isEmpty())
            continue;
        Job job{filename, filePath, QFileInfo(_get_original_filename(filename)).completeBaseName(), false, {}};
        const QJsonValue stored = m_metaStore.value(filename);
        if (stored.isObject()) {
            job.hasStored = true;
            job.stored = stored.toObject();
        }
        jobs.append(job);
    }

    // The tags come back in batches of kWarmBatch files, each merged into
    // the cache and the tag store as it arrives: a library too big to read
    // within one drive used to keep nothing (everything arrived at the end,
    // which never came) and started from zero at every boot.
    auto *watcher = new QFutureWatcher<QList<Result>>(this);
    const QPointer<QFutureWatcher<QList<Result>>> guard(watcher);
    const auto taken = std::make_shared<int>(0);
    const auto sinceSave = std::make_shared<QElapsedTimer>();
    const auto newFiles = std::make_shared<QStringList>();   // read for the first time: covers to fetch
    const auto takeBatches = [this, guard, taken, sinceSave, newFiles, generation]() {
        if (!guard)
            return;
        const QFuture<QList<Result>> future = guard->future();
        const bool current = generation == m_warmGeneration;
        while (*taken < future.resultCount()) {
            const QList<Result> results = future.resultAt((*taken)++);
            for (const Result &r : results) {
                // A tag read is worth keeping whichever list it was made for
                // (the store checks size and mtime before it believes an entry)
                if (!r.fromStore) {
                    if (r.exists) {
                        QJsonObject e;
                        e[QStringLiteral("title")] = r.meta.title;
                        e[QStringLiteral("artist")] = r.meta.artist;
                        e[QStringLiteral("album")] = r.meta.album;
                        e[QStringLiteral("duration")] = r.meta.durationSeconds;
                        e[QStringLiteral("size")] = double(r.size);
                        e[QStringLiteral("mtime")] = double(r.mtime);
                        m_metaStore[r.filename] = e;
                    } else if (r.hadStored) {
                        m_metaStore.remove(r.filename);   // deleted or renamed track
                    }
                    if (r.exists || r.hadStored) {
                        m_metaStoreDirty = true;
                        // Written soon after the first batch and then every
                        // kWarmSaveMs while the pass runs (the whole store is
                        // one file); the end of the pass and the destructor
                        // write what is left
                        if (!sinceSave->isValid() || sinceSave->elapsed() >= kWarmSaveMs) {
                            sinceSave->start();
                            if (!m_metaStoreSaveTimer.isActive())
                                m_metaStoreSaveTimer.start();
                        }
                    }
                }
                if (current && !m_metadataCache.contains(r.filename))
                    m_metadataCache.insert(r.filename, r.meta);
                if (current && r.exists && m_namesPending.contains(r.filename))
                    _tidy_name(r.filename);
                if (current && r.exists && !r.fromStore)
                    newFiles->append(r.filename);
            }
        }
    };
    m_warmDrain = takeBatches;   // for the destructor: what was read and not yet delivered
    connect(watcher, &QFutureWatcher<QList<Result>>::resultReadyAt, this, [takeBatches](int) { takeBatches(); });
    connect(watcher, &QFutureWatcher<QList<Result>>::finished, this,
            [this, watcher, takeBatches, newFiles, cancel, generation, files]() {
        takeBatches();
        watcher->deleteLater();
        if (generation != m_warmGeneration)
            return;   // the playlist changed meanwhile; its own pass reports
        m_warmDrain = nullptr;
        m_warmRunning = false;
        m_warmFiles.clear();
        if (m_metaStoreDirty && !m_metaStoreSaveTimer.isActive())
            m_metaStoreSaveTimer.start();
        _save_display_names_if_changed();
        _fetch_covers(*newFiles, cancel);
        _finish_stats(files);
    });
    const QFuture<QList<Result>> work = QtConcurrent::run([jobs, cancel](QPromise<QList<Result>> &promise) {
        QList<Result> out;
        out.reserve(kWarmBatch);
        for (const Job &j : jobs) {
            if (cancel->load())
                break;
            Result r;
            r.filename = j.filename;
            r.hadStored = j.hasStored;
            const QFileInfo fi(j.filePath);
            r.exists = fi.exists();
            if (r.exists) {
                r.size = fi.size();
                r.mtime = fi.lastModified().toSecsSinceEpoch();
            }
            if (r.exists && j.hasStored && j.stored.value(QStringLiteral("size")).toDouble() == double(r.size)
                && qint64(j.stored.value(QStringLiteral("mtime")).toDouble()) == r.mtime) {
                r.fromStore = true;
                r.meta = {j.stored.value(QStringLiteral("title")).toString(),
                          j.stored.value(QStringLiteral("artist")).toString(),
                          j.stored.value(QStringLiteral("album")).toString(),
                          j.stored.value(QStringLiteral("duration")).toInt()};
            } else {
                r.meta = _read_tags(j.filePath, j.baseName);
            }
            out.append(r);
            if (out.size() >= kWarmBatch) {
                promise.addResult(out);
                out.clear();
            }
        }
        if (!out.isEmpty())
            promise.addResult(out);
    });
    _track(QFuture<void>(work));
    watcher->setFuture(work);
#endif
}

// The covers of songs seen for the first time, one per album, written to the
// art cache on a worker: get_album_art finds them there by name, where it
// would otherwise open the song on the UI thread as its row scrolls in
void MediaManager::_fetch_covers(const QStringList &files, const std::shared_ptr<std::atomic_bool> &cancel)
{
#ifdef OCTAVE_TAGLIB
    QList<QPair<QString, QString>> jobs;   // album id, one of its songs
    QSet<QString> seen;
    for (const QString &filename : files) {
        if (jobs.size() >= m_maxCacheFiles)
            break;   // more than the cache keeps
        if (!m_metadataCache.contains(filename))
            continue;
        const QString albumId = _get_album_id(filename);
        if (seen.contains(albumId) || m_albumArtCache.contains(albumId))
            continue;
        const QString filePath = _get_file_path(filename);
        if (filePath.isEmpty())
            continue;
        seen.insert(albumId);
        jobs.append({albumId, filePath});
    }
    if (jobs.isEmpty())
        return;
    _track(QtConcurrent::run([this, jobs, cancel] {   // uses this: the destructor waits
        for (const auto &job : jobs) {
            if (cancel->load())
                return;
            if (_cached_art_url_for(job.first).isEmpty())
                _extract_art_for(job.second, job.first);
        }
    }));
#else
    Q_UNUSED(files) Q_UNUSED(cancel)
#endif
}

QString MediaManager::_format_duration(qint64 ms)
{
    return UnitsFn::formatDuration(double(ms));
}

QString MediaManager::get_total_duration()
{
    if (!m_statsCache.isValid)
        _calculate_all_stats();
    return m_statsCache.totalDurationFormatted;
}

int MediaManager::get_album_count()
{
    if (!m_statsCache.isValid)
        _calculate_all_stats();
    return m_statsCache.albumCount;
}

int MediaManager::get_artist_count()
{
    if (!m_statsCache.isValid)
        _calculate_all_stats();
    return m_statsCache.artistCount;
}

// ─── Sorting ───────────────────────────────────────────────────────

QStringList MediaManager::sort_media_files(const QString &sortColumn, bool ascending)
{
    QStringList files = m_currentPlaylist.isEmpty() ? get_media_files(false) : m_currentPlaylist;

    const bool byTitle = sortColumn == QStringLiteral("title");
    const bool byAlbum = sortColumn == QStringLiteral("album");
    const bool byArtist = sortColumn == QStringLiteral("artist");
    if (!byTitle && !byAlbum && !byArtist)
        return files;

    if (!byTitle) {
#ifdef OCTAVE_TAGLIB
        // Sort by what is known: no file is opened here. Tags still on
        // their way (a playlist just selected) count as "Unknown ..." for
        // now, and the statistics signals that end the background pass are
        // when a view sorts again (MediaPlayer.qml does).
        _calculate_all_stats();
#else
        for (const QString &f : std::as_const(files))
            _cache_metadata(f);
#endif
    }

    // One key per file, made once: the comparator used to build two for
    // every comparison, through a cache lookup that could read the file
    QList<QPair<QString, QString>> keyed;
    keyed.reserve(files.size());
    for (const QString &f : std::as_const(files)) {
        QString key;
        if (byTitle) {
            key = QFileInfo(f).completeBaseName();
        } else {
            const auto it = m_metadataCache.constFind(f);
            if (it != m_metadataCache.constEnd())
                key = byAlbum ? it->album : it->artist;
            else
                key = byAlbum ? QStringLiteral("Unknown Album") : QStringLiteral("Unknown Artist");
        }
        keyed.append({cleanForSort(key), f});
    }
    std::stable_sort(keyed.begin(), keyed.end(), [ascending](const auto &a, const auto &b) {
        return ascending ? a.first < b.first : a.first > b.first;
    });
    for (int i = 0; i < keyed.size(); ++i)
        files[i] = keyed.at(i).second;
    return files;
}

// ─── Playback state persistence ────────────────────────────────────

void MediaManager::_save_playback_state_debounced()
{
    m_saveStateTimer.start();
}

void MediaManager::_save_playback_state_now()
{
    if (!m_settingsManager)
        return;

    const QString currentSong = get_current_file();
    const int currentPosition = static_cast<int>(_player_position());
    const QString currentPlaylist = m_currentPlaylistName;

    if (!currentSong.isEmpty()) {
        m_settingsManager->save_playback_state(currentSong, currentPosition, currentPlaylist);
    }
}

void MediaManager::_restore_playback_state()
{
    if (!m_settingsManager)
        return;

    const QString lastSong = m_settingsManager->get_last_played_song();
    const int lastPosition = m_settingsManager->get_last_played_position();
    const QString lastPlaylist = m_settingsManager->get_last_played_playlist();
    // Not when Android Auto owned the music at shutdown: it resumes instead
    // (NowPlaying, mediaLastSource)
    const bool autoPlay = m_settingsManager->get_auto_play_on_startup()
                          && m_settingsManager->get_setting(QStringLiteral("mediaLastSource")).toString()
                                 != QLatin1String("androidauto");

    // Restore shuffle state
    if (m_settingsManager->get_persist_shuffle_state()) {
        bool restoreShuffle = m_settingsManager->get_last_shuffle_state();
        if (restoreShuffle && !m_shuffle) {
            m_shuffle = true;
            emit shuffleStateChanged(true);
            qCInfo(lcMedia) << "Restored persistent shuffle state: ON";
        }
    }

    qCInfo(lcMedia) << "Restoring playback state: song=" << lastSong
                     << "position=" << lastPosition
                     << "playlist=" << lastPlaylist
                     << "autoPlay=" << autoPlay;

    if (lastSong.isEmpty())
        return;

    // Select playlist if it exists
    if (!lastPlaylist.isEmpty() && m_playlists.contains(lastPlaylist))
        select_playlist(lastPlaylist);

    if (!m_currentPlaylist.contains(lastSong)) {
        qCInfo(lcMedia) << "Last played song not found in current playlist:" << lastSong;
        return;
    }

    // If shuffle was restored, shuffle with last song at front
    if (m_shuffle) {
        m_originalFiles = m_currentPlaylist;
        QStringList shuffled = m_currentPlaylist;
        std::random_device rd;
        std::mt19937 rng(rd());
        std::shuffle(shuffled.begin(), shuffled.end(), rng);
        int idx = shuffled.indexOf(lastSong);
        if (idx > 0)
            shuffled.swapItemsAt(0, idx);
        m_currentPlaylist = shuffled;
        emit mediaListChanged(m_currentPlaylist);
    }

    // Set up player
    const QString filePath = _get_file_path(lastSong);
    if (filePath.isEmpty() || !QFile::exists(filePath)) {
        qCInfo(lcMedia) << "Last played file not found:" << filePath;
        return;
    }

    m_currentIndex = m_currentPlaylist.indexOf(lastSong);
    m_player->setSource(sourceUrl(filePath));

    emit currentMediaChanged(lastSong);
    _emit_metadata(lastSong);
    get_formatted_duration(lastSong);

    // Set position after delay
    if (lastPosition > 0) {
        QTimer::singleShot(100, this, [this, lastPosition]() {
            m_player->setPosition(lastPosition);
        });
    }

    // Auto-play if enabled
    if (autoPlay) {
        QTimer::singleShot(500, this, [this]() {
            m_player->play();
            _set_playing_state(true);
        });
    }

    qCInfo(lcMedia) << "Playback state restored:" << lastSong << "at" << lastPosition << "ms";
}

void MediaManager::_set_playing_state(bool isPlaying)
{
    m_isPlaying = isPlaying;
    m_isPaused = !isPlaying;
    emit playStateChanged(isPlaying);
}

// ─── Pre-caching ───────────────────────────────────────────────────

void MediaManager::_precache_neighbors_start()
{
    if (m_currentPlaylist.isEmpty())
        return;

    const int idx = m_currentIndex;
    const QStringList playlist = m_currentPlaylist; // snapshot
    const int n = playlist.size();
    // Bail on the "no current track" sentinel (-1) or a stale index that
    // outlived a playlist shrink.
    if (n == 0 || idx < 0 || idx >= n)
        return;

    QStringList neighbors;
    for (int offset = -3; offset <= 3; ++offset) {
        if (offset == 0)
            continue;
        // Euclidean modulo. C++ truncates toward zero, so a single "+ n" only
        // normalises while |offset| <= n — a 2-track playlist at idx 0 with
        // offset -3 yields -1 % 2 == -1 and trips QList::at's assert.
        const int j = ((idx + offset) % n + n) % n;
        const QString &track = playlist.at(j);
        // Playlists shorter than the +/-3 window wrap onto themselves; don't
        // re-cache the current track or queue the same file repeatedly.
        if (j == idx || neighbors.contains(track))
            continue;
        neighbors.append(track);
    }

    if (neighbors.isEmpty())
        return;

#ifndef OCTAVE_TAGLIB
    // Mobile reads tags through the platform (cheap); keep it on this thread.
    _precache_tracks(neighbors);
#else
    // Phase 1 (worker): read tags for tracks not yet known. Phase 2 (GUI):
    // insert them, then hand the tracks still lacking a cover to a worker that
    // writes the cover file. Phase 3 (GUI): record the URLs. The caches are
    // only ever touched here on the GUI thread; the old version mutated them
    // from the worker while delegates read them.
    struct TagJob { QString filename, filePath, baseName; };
    QList<TagJob> tagJobs;
    for (const QString &f : neighbors) {
        if (m_metadataCache.contains(f))
            continue;
        const QString path = _get_file_path(f);
        if (path.isEmpty())
            continue;
        MediaMetadata stored;
        if (_meta_from_store(f, path, &stored)) {
            m_metadataCache.insert(f, stored);
            continue;
        }
        tagJobs.append({f, path, QFileInfo(_get_original_filename(f)).completeBaseName()});
    }
    auto *tagWatcher = new QFutureWatcher<QList<QPair<QString, MediaMetadata>>>(this);
    connect(tagWatcher, &QFutureWatcher<QList<QPair<QString, MediaMetadata>>>::finished, this,
            [this, tagWatcher, neighbors, tagJobs]() {
        tagWatcher->deleteLater();
        const auto results = tagWatcher->result();
        for (int i = 0; i < results.size(); ++i) {
            const QString &f = results[i].first;
            if (!m_metadataCache.contains(f)) {
                m_metadataCache.insert(f, results[i].second);
                _meta_to_store(f, tagJobs[i].filePath, results[i].second);
            }
        }
        // Covers
        struct ArtJob { QString albumId, filePath; };
        QList<ArtJob> artJobs;
        for (const QString &f : neighbors) {
            if (!m_metadataCache.contains(f))
                continue;
            const QString albumId = _get_album_id(f);
            if (m_albumArtCache.contains(albumId))
                continue;
            const QString cached = _cached_art_url_for(albumId);
            if (!cached.isEmpty()) {
                m_albumArtCache.insert(albumId, cached);
                continue;
            }
            const QString path = _get_file_path(f);
            if (!path.isEmpty() && QFile::exists(path))
                artJobs.append({albumId, path});
        }
        if (artJobs.isEmpty())
            return;
        auto *artWatcher = new QFutureWatcher<QList<QPair<QString, QString>>>(this);
        connect(artWatcher, &QFutureWatcher<QList<QPair<QString, QString>>>::finished, this,
                [this, artWatcher]() {
            artWatcher->deleteLater();
            for (const auto &r : artWatcher->result()) {
                if (!r.second.isEmpty() && !m_albumArtCache.contains(r.first)) {
                    _manage_cache(r.first);
                    m_albumArtCache.insert(r.first, r.second);
                }
            }
        });
        const QFuture<QList<QPair<QString, QString>>> artWork = QtConcurrent::run([this, artJobs]() {
            QList<QPair<QString, QString>> out;
            for (const ArtJob &j : artJobs)
                out.append({j.albumId, _extract_art_for(j.filePath, j.albumId)});
            return out;
        });
        _track(QFuture<void>(artWork));   // uses this: the destructor waits
        artWatcher->setFuture(artWork);
    });
    tagWatcher->setFuture(QtConcurrent::run([tagJobs]() {
        QList<QPair<QString, MediaMetadata>> out;
        for (const TagJob &j : tagJobs)
            out.append({j.filename, _read_tags(j.filePath, j.baseName)});
        return out;
    }));
#endif
}

void MediaManager::_precache_tracks(const QStringList &filenames)
{
    // Synchronous variant (mobile): tags via the platform, covers via cache
    for (const QString &filename : filenames) {
        _cache_metadata(filename);
        get_album_art(filename);
    }
}

QString MediaManager::get_default_media_dir()
{
    return m_defaultMediaDir;
}

QStringList MediaManager::musicBrowseRoots() const
{
    // Not the whole home folder: its Music folder, the app's own media
    // folder, removable media and the folder in use
    QStringList roots{QStandardPaths::writableLocation(QStandardPaths::MusicLocation),
                      m_defaultMediaDir,
                      QStringLiteral("/media"), QStringLiteral("/mnt"), QStringLiteral("/run/media"),
                      QStringLiteral("/storage")};
    // The folder in use, wherever it is, but never the whole filesystem
    if (!m_mediaDir.isEmpty() && QFileInfo(m_mediaDir).canonicalFilePath() != QDir::rootPath()
        && !QDir(m_mediaDir).isRoot())
        roots.append(m_mediaDir);
    roots.removeAll(QString());
    return roots;
}

QString MediaManager::libraryArtFile(const QString &filename)
{
    if (filename.isEmpty() || !m_allMusicFilePaths.contains(filename))
        return {};
    const QUrl url(get_album_art(filename));
    if (!url.isLocalFile())
        return {};
    return OctaveService::StaticFiles::insideDir(url.toLocalFile(), m_tempDir);
}

QVariantMap MediaManager::browse_music_folders(const QString &path)
{
    return FolderBrowser::list(path, musicBrowseRoots(), s_audioExtensions);
}

bool MediaManager::pick_browser_library()
{
#ifdef OCTAVE_WASM
    WebMusicLibrary::pick(s_audioExts, [this](const QString &root, int songCount) {
        if (root.isEmpty()) {
            emit scanProgress(QStringLiteral("[ERROR] The folder picked is empty"));
            return;
        }
        if (songCount == 0) {   // the library in use stays
            emit scanProgress(QStringLiteral("[ERROR] No music in the folder picked"));
            return;
        }
        // A new root on every pick (/weblibrary/<n>/...), so this always rescans
        if (m_settingsManager)
            m_settingsManager->save_media_folder(root);
        else
            set_library_root(root);
    });
    return true;
#else
    return false;
#endif
}

QString MediaManager::get_media_folder_name()
{
    return QFileInfo(m_mediaDir).fileName();
}
