// MediaManager playback robustness: a missing track must not silently stop
// playback, shuffle must survive a playlist re-select (what a library rescan
// does), and a truncated cover in the cache is never served. Runs against a
// real MediaManager and a scanned temp library (the "songs" are placeholder bytes; nothing here
// waits for the player to decode them).

#include <QAudioDevice>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QtEndian>
#include <QFile>
#include <QMediaDevices>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QUuid>
#include <QUrl>

#include <memory>

#include "managers/mediamanager.h"
#include "managers/settingsmanager.h"

class TstMediaManager : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QVERIFY(m_home.isValid());
        qputenv("HOME", m_home.path().toUtf8());
        qputenv("XDG_CONFIG_HOME", (m_home.path() + "/config").toUtf8());
        qputenv("APPDATA", (m_home.path() + "/appdata").toUtf8());
    }

    void pickedAudioOutputIsUsedWhilePresent()
    {
        SettingsManager sm;
        MediaManager mm;
        mm.setSettingsManager(&sm);
        QSignalSpy outputs(&mm, &MediaManager::audioOutputsChanged);

        // Not plugged in (CI has no outputs at all): the system default
        sm.save_audio_output_device(QStringLiteral("no-such-output"));
        QCOMPARE(outputs.count(), 1);
        QCOMPARE(mm.m_audioOutput->device(), QMediaDevices::defaultAudioOutput());

        // With a real second output, picking it moves playback there and back
        const QList<QAudioDevice> all = QMediaDevices::audioOutputs();
        for (const QAudioDevice &d : all) {
            if (d.isDefault())
                continue;
            sm.save_audio_output_device(QString::fromUtf8(d.id()));
            QCOMPARE(mm.m_audioOutput->device(), d);
            QCOMPARE(mm.currentAudioOutput(), d.description());
            sm.save_audio_output_device(QString());
            QCOMPARE(mm.m_audioOutput->device(), QMediaDevices::defaultAudioOutput());
            break;
        }
        QCOMPARE(mm.audioOutputs().size(), all.size());
    }

    void missingTrackSkipsToNextPlayable()
    {
        auto mm = library({"a.mp3", "b.mp3", "c.mp3"});
        removeSongs({"a.mp3", "c.mp3"});   // deleted since the scan
        QSignalSpy started(mm.get(), &MediaManager::currentMediaChanged);

        mm->play_file("a.mp3");

        QCOMPARE(started.count(), 1);
        QCOMPARE(started.first().at(0).toString(), QStringLiteral("b.mp3"));
        QVERIFY(mm->is_playing());
        QCOMPARE(mm->get_current_file(), QStringLiteral("b.mp3"));
    }

    void allTracksMissingStopsCleanly()
    {
        auto mm = library({"a.mp3", "b.mp3", "c.mp3"});
        removeSongs({"a.mp3", "b.mp3", "c.mp3"});
        QSignalSpy state(mm.get(), &MediaManager::playStateChanged);
        QSignalSpy started(mm.get(), &MediaManager::currentMediaChanged);

        mm->play_file("a.mp3");

        QVERIFY(!mm->is_playing());
        QVERIFY(!state.isEmpty());
        QCOMPARE(state.last().at(0).toBool(), false);
        QVERIFY(started.isEmpty());
        QCOMPARE(mm->m_consecutiveBadTracks, 0);   // reset for the next attempt
    }

    void shuffleSurvivesReselectWithCurrentSongFirst()
    {
        QStringList files;
        for (int i = 0; i < 40; ++i)
            files << QStringLiteral("%1.mp3").arg(i, 2, 10, QLatin1Char('0'));
        auto mm = library(files);
        mm->play_file("17.mp3");
        mm->toggle_shuffle();
        QVERIFY(mm->is_shuffled());

        mm->select_playlist(m_playlist);   // what a library rescan does

        QStringList list = mm->get_current_song_list();
        QCOMPARE(list.first(), QStringLiteral("17.mp3"));
        QStringList sorted = list;
        sorted.sort();
        QCOMPARE(sorted, files);
        // 39! orderings: an alphabetical result would mean shuffle was dropped
        QStringList rest = list.mid(1), restSorted = rest;
        restSorted.sort();
        QVERIFY(rest != restSorted);
    }

    void selectPlaylistWithoutShuffleIsAlphabetical()
    {
        auto mm = library({"c.mp3", "a.mp3", "b.mp3"});
        mm->select_playlist(m_playlist);
        QCOMPARE(mm->get_current_song_list(), (QStringList{"a.mp3", "b.mp3", "c.mp3"}));
    }

    void sanitizeMetadata_data()
    {
        QTest::addColumn<QString>("in");
        QTest::addColumn<QString>("out");
        QTest::newRow("plain") << QStringLiteral("No One Knows") << QStringLiteral("No One Knows");
        QTest::newRow("empty") << QString() << QString();
        QTest::newRow("only spaces") << QStringLiteral("   ") << QString();
        QTest::newRow("control chars become spaces, collapsed")
            << (QStringLiteral("Track") + QChar(0x01) + QStringLiteral("Name") + QChar(0x1f) + QChar(0)
                + QStringLiteral("End"))
            << QStringLiteral("Track Name End");
        QTest::newRow("tabs and newlines")
            << QStringLiteral("  Song\tTitle\r\nPart 2  ") << QStringLiteral("Song Title Part 2");
        QTest::newRow("accents (NFC)") << QStringLiteral("Beyonc\u00e9") << QStringLiteral("Beyonc\u00e9");
        QTest::newRow("combining mark kept (NFD)")
            << QStringLiteral("Beyonce\u0301") << QStringLiteral("Beyonce\u0301");
        // UTF-8 read as Latin-1 can't be told apart from real Latin-1 text: kept as is
        QTest::newRow("mojibake kept") << QStringLiteral("Beyonc\u00c3\u00a9") << QStringLiteral("Beyonc\u00c3\u00a9");
        QTest::newRow("emoji kept") << QString::fromUtf8("\U0001F3B8 Song") << QString::fromUtf8("\U0001F3B8 Song");
        QTest::newRow("joined emoji kept")
            << QString::fromUtf8("\U0001F468\u200D\U0001F469\u200D\U0001F467 Family")
            << QString::fromUtf8("\U0001F468\u200D\U0001F469\u200D\U0001F467 Family");
        QTest::newRow("lone surrogate dropped")
            << (QStringLiteral("A") + QChar(0xD83C) + QStringLiteral("B")) << QStringLiteral("A B");
        QTest::newRow("CJK") << QString::fromUtf8("\u6771\u4eac") << QString::fromUtf8("\u6771\u4eac");
    }

    void sanitizeMetadata()
    {
        QFETCH(QString, in);
        QFETCH(QString, out);
        QCOMPARE(MediaManager::_sanitize_metadata(in), out);
    }

    void sanitizeMetadataCapsLength()
    {
        const QString longText(300, QLatin1Char('a'));
        const QString capped = MediaManager::_sanitize_metadata(longText);
        QCOMPARE(capped.size(), 200);
        QVERIFY(capped.endsWith(QStringLiteral("...")));
        QCOMPARE(MediaManager::_sanitize_metadata(longText, 10), QStringLiteral("aaaaaaa..."));
        QCOMPARE(MediaManager::_sanitize_metadata(QString(200, QLatin1Char('a'))).size(), 200);   // at the cap: untouched

        // The cut never splits an emoji's surrogate pair
        const QString guitar = QString::fromUtf8("\U0001F3B8");
        const QString cut = MediaManager::_sanitize_metadata(QStringLiteral("abcdef") + guitar + QStringLiteral("xyz"), 10);
        QVERIFY2(!cut.isEmpty() && !cut.at(cut.size() - 4).isHighSurrogate(), qPrintable(cut));
        QCOMPARE(cut, QStringLiteral("abcdef..."));
    }

    void zeroByteCoverIsNotServed()
    {
        MediaManager mm;
        const QString albumId = QStringLiteral("Album_Artist");
        const QByteArray hash = QCryptographicHash::hash((albumId + "_0").toUtf8(), QCryptographicHash::Sha256)
                                    .toHex().left(16);
        QDir().mkpath(mm.m_tempDir);
        const QString path = mm.m_tempDir + "/cover_" + QString::fromLatin1(hash) + ".jpg";

        // Truncated by an older build's in-place write
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.close();
        QCOMPARE(mm._cached_art_url_for(albumId), QString());

        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("\xff\xd8jpeg");
        f.close();
        QCOMPARE(mm._cached_art_url_for(albumId), QUrl::fromLocalFile(path).toString());
        QFile::remove(path);
    }

    void browseRootsLeaveTheHomeFolderOut()
    {
        MediaManager mm;
        const QStringList roots = mm.musicBrowseRoots();
        QVERIFY(!roots.contains(QDir::homePath()));
        QVERIFY(!roots.contains(QDir::rootPath()));
        QVERIFY(mm.browse_music_folders(QDir::homePath()).contains("error"));
    }

    void libraryArtOnlyFromTheArtCache()
    {
        // GET /art?song=: a library song's cover through the manager's own
        // lookup, and only a file in its art cache
        auto mm = library({"a.mp3"});
        QVERIFY(mm->libraryArtFile("a.mp3").isEmpty());          // no cover
        QVERIFY(mm->libraryArtFile("not-in-library.mp3").isEmpty());
        QVERIFY(mm->libraryArtFile("../../etc/passwd").isEmpty());
        QVERIFY(mm->libraryArtFile("").isEmpty());

        QDir().mkpath(mm->m_tempDir);
        const QString cover = mm->m_tempDir + "/cover_test.jpg";
        QFile f(cover);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("\xff\xd8\xff");
        f.close();
        const QString albumId = mm->_get_album_id("a.mp3");
        mm->m_albumArtCache.insert(albumId, QUrl::fromLocalFile(cover).toString());
        QCOMPARE(mm->libraryArtFile("a.mp3"), QFileInfo(cover).canonicalFilePath());

        // A cache entry naming a file elsewhere is never served
        QTemporaryDir elsewhere;
        const QString outside = elsewhere.filePath("x.jpg");
        QFile o(outside);
        QVERIFY(o.open(QIODevice::WriteOnly));
        o.close();
        mm->m_albumArtCache.insert(albumId, QUrl::fromLocalFile(outside).toString());
        QVERIFY(mm->libraryArtFile("a.mp3").isEmpty());
        QFile::remove(cover);
    }

    // The library check compares Qt paths ('/' on every system). It used the
    // native separator and so refused every file on Windows
    void aFileInTheLibraryIsInsideIt()
    {
        QTemporaryDir lib;
        QVERIFY(QDir(lib.path()).mkpath("Road"));
        QVERIFY(QDir(lib.path() + "2").mkpath("."));
        const QString song = lib.path() + "/Road/a.mp3";
        QFile f(song);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        QVERIFY(MediaManager::_is_safe_path(lib.path(), song));
        QVERIFY(MediaManager::_is_safe_path(lib.path(), lib.path() + QDir::separator() + "Road" + QDir::separator() + "a.mp3"));
        QVERIFY(MediaManager::_is_safe_path(lib.path(), lib.path() + "/Road/not-there-yet.mp3"));
        QVERIFY(MediaManager::_is_safe_path(lib.path(), lib.path()));
        QVERIFY(!MediaManager::_is_safe_path(lib.path(), lib.path() + "2/a.mp3"));   // a sibling that shares the prefix
        QVERIFY(!MediaManager::_is_safe_path(lib.path(), lib.path() + "/Road/../../etc/passwd"));
        QVERIFY(!MediaManager::_is_safe_path(lib.path() + "/missing", song));
        QDir(lib.path() + "2").removeRecursively();
    }

    // The playlist statistics: asking returns at once with nothing read on
    // this thread; the tags are read in the background and the three
    // signals carry the result
    void statisticsArriveBySignalNotByBlocking()
    {
        auto mm = taggedLibrary({{"stat-a.wav", "One", "Ann", "First"},
                                 {"stat-b.wav", "Two", "Ann", "Second"},
                                 {"stat-c.wav", "Three", "Bob", "Second"}});
        QSignalSpy duration(mm.get(), &MediaManager::totalDurationChanged);
        QSignalSpy albums(mm.get(), &MediaManager::albumCountChanged);
        QSignalSpy artists(mm.get(), &MediaManager::artistCountChanged);

        // select_playlist() has asked already; asking again changes nothing
        mm->get_total_duration();
        mm->get_album_count();
        QVERIFY(!mm->m_statsCache.isValid);
        QVERIFY(mm->m_metadataCache.isEmpty());   // no file was opened here
        QCOMPARE(duration.count(), 0);

        QTRY_COMPARE_WITH_TIMEOUT(duration.count(), 1, 10000);
        QCOMPARE(albums.count(), 1);
        QCOMPARE(artists.count(), 1);
        QCOMPARE(albums.first().at(0).toInt(), 2);
        QCOMPARE(artists.first().at(0).toInt(), 2);
        QCOMPARE(duration.first().at(0).toString(), mm->_format_duration(3000));   // three 1 s tracks
        // and from then on the getters have them
        QCOMPARE(mm->get_album_count(), 2);
        QCOMPARE(mm->get_artist_count(), 2);
        QCOMPARE(mm->get_total_duration(), mm->_format_duration(3000));
        QCOMPARE(mm->get_album("stat-c.wav"), QStringLiteral("Second"));
    }

    // More tracks than the old 1000-entry tag cache held: a sort by album
    // or artist opens no file (it used to re-read tags inside the
    // comparator once the cache started evicting)
    void aSortOfABigPlaylistReadsNoTags()
    {
        const int n = 1100;
        QList<Song> songs;
        for (int i = 0; i < n; ++i)
            songs.append({QStringLiteral("big%1.wav").arg(i, 4, 10, QLatin1Char('0')), QStringLiteral("T%1").arg(i),
                          QStringLiteral("Artist %1").arg(i % 13, 2, 10, QLatin1Char('0')),
                          QStringLiteral("Album %1").arg(i % 7, 2, 10, QLatin1Char('0'))});
        const int before = MediaManager::s_tagReads.load();
        auto mm = taggedLibrary(songs);
        QSignalSpy duration(mm.get(), &MediaManager::totalDurationChanged);
        QTRY_VERIFY_WITH_TIMEOUT(duration.count() >= 1, 60000);
        waitForBackground(mm.get());
        QCOMPARE(mm->m_metadataCache.size(), n);
        QCOMPARE(mm->get_album_count(), 7);
        QCOMPARE(mm->get_artist_count(), 13);
        QVERIFY(MediaManager::s_tagReads.load() - before >= n);   // every file was read, in the background

        const int afterWarm = MediaManager::s_tagReads.load();
        QElapsedTimer t;
        t.start();
        const QStringList byAlbum = mm->sort_media_files("album", true);
        const QStringList byAlbumDown = mm->sort_media_files("album", false);
        const QStringList byArtist = mm->sort_media_files("artist", true);
        mm->sort_media_files("title", true);
        QCOMPARE(MediaManager::s_tagReads.load(), afterWarm);
        QVERIFY2(t.elapsed() < 3000, qPrintable(QString::number(t.elapsed())));

        QCOMPARE(byAlbum.size(), n);
        QCOMPARE(mm->get_album(byAlbum.first()), QStringLiteral("Album 00"));
        QCOMPARE(mm->get_album(byAlbum.last()), QStringLiteral("Album 06"));
        QCOMPARE(mm->get_album(byAlbumDown.first()), QStringLiteral("Album 06"));
        QCOMPARE(mm->get_band(byArtist.first()), QStringLiteral("Artist 00"));
        QCOMPARE(mm->get_band(byArtist.last()), QStringLiteral("Artist 12"));
        for (int i = 1; i < n; ++i)
            QVERIFY(mm->get_album(byAlbum.at(i - 1)) <= mm->get_album(byAlbum.at(i)));
        QCOMPARE(MediaManager::s_tagReads.load(), afterWarm);
    }

    // A second visit takes the tags from the tag store: no file is opened
    void aKnownLibraryIsNotReadAgain()
    {
        const QList<Song> songs{{"again-a.wav", "One", "Ann", "First"}, {"again-b.wav", "Two", "Bob", "Second"}};
        {
            auto mm = taggedLibrary(songs);
            QSignalSpy duration(mm.get(), &MediaManager::totalDurationChanged);
            QTRY_VERIFY_WITH_TIMEOUT(duration.count() >= 1, 10000);
            waitForBackground(mm.get());
        }   // destroyed: the store is written
        const int before = MediaManager::s_tagReads.load();
        auto mm = std::make_unique<MediaManager>();
        QSignalSpy duration(mm.get(), &MediaManager::totalDurationChanged);
        mm->set_library_root(m_lib->path());
        mm->select_playlist("Road");
        QTRY_VERIFY_WITH_TIMEOUT(duration.count() >= 1, 10000);
        waitForBackground(mm.get());
        QCOMPARE(mm->get_artist_count(), 2);
        QCOMPARE(MediaManager::s_tagReads.load(), before);
    }

    // A name with nothing to tidy is remembered like a tidied one, so the
    // next start does not look at the file again (here: with no tag store,
    // it would open it)
    void aCleanNameIsLookedAtOnce()
    {
        const QList<Song> songs{{"Plain Title.wav", "Plain Title", "Ann", "First"},
                                {"Ann - 01 Other_Title.wav", "Other", "Ann", "First"}};
        QString tidied;
        {
            auto mm = taggedLibrary(songs);
            QTRY_VERIFY_WITH_TIMEOUT(mm->m_namesPending.isEmpty(), 10000);
            QCOMPARE(mm->get_display_name("Plain Title.wav"), QStringLiteral("Plain Title"));
            tidied = mm->get_display_name("Ann - 01 Other_Title.wav");
            QVERIFY(tidied != QStringLiteral("Ann - 01 Other_Title"));
        }
        auto mm = std::make_unique<MediaManager>();
        QVERIFY(mm->m_displayNames.contains("Plain Title.wav"));
        for (const Song &song : songs)
            mm->m_metaStore.remove(song.file);
        const int gui = MediaManager::s_guiTagReads.load();
        mm->set_library_root(m_lib->path());
        QCOMPARE(MediaManager::s_guiTagReads.load(), gui);
        QCOMPARE(mm->get_display_name("Plain Title.wav"), QStringLiteral("Plain Title"));
        QCOMPARE(mm->get_display_name("Ann - 01 Other_Title.wav"), tidied);
        waitForBackground(mm.get());
    }

    // The first scan of a new library opens no file on this thread: the names
    // that need the artist come with the tags of the background pass
    void aNewLibraryIsNamedInTheBackground()
    {
        const QString id = QUuid::createUuid().toString(QUuid::Id128).left(8);   // names the tag store has never seen
        const QString first = "Nan - 01 " + id + "_one.wav", second = "Nan - 02 " + id + "_two.wav";
        const int gui = MediaManager::s_guiTagReads.load();
        auto mm = taggedLibrary({{first, "One", "Nan", "First"}, {second, "Two", "Nan", "First"}});
        QCOMPARE(MediaManager::s_guiTagReads.load(), gui);
        QCOMPARE(mm->m_namesPending.size(), 2);
        QCOMPARE(mm->get_display_name(first), QFileInfo(first).completeBaseName());   // for now

        QSignalSpy duration(mm.get(), &MediaManager::totalDurationChanged);   // the lists read their rows again
        QTRY_VERIFY_WITH_TIMEOUT(duration.count() >= 1, 10000);
        QVERIFY(mm->m_namesPending.isEmpty());
        const QString name = mm->get_display_name(first);
        QVERIFY2(!name.contains("Nan") && name.contains(id + " one"), qPrintable(name));
        QCOMPARE(MediaManager::s_guiTagReads.load(), gui);
        waitForBackground(mm.get());
        // Kept without waiting for the app to quit
        auto next = std::make_unique<MediaManager>();
        QCOMPARE(next->get_display_name(first), name);
    }

    // The song that plays before the pass got to it has its tags read for
    // that, and its name with them
    void theSongThatPlaysIsNamedAtOnce()
    {
        const QString file = "Nan - 01 " + QUuid::createUuid().toString(QUuid::Id128).left(8) + "_x.wav";
        auto mm = taggedLibrary({{file, "One", "Nan", "First"}});
        QVERIFY(mm->m_namesPending.contains(file));
        mm->_cache_metadata(file);
        QVERIFY(!mm->get_display_name(file).contains("Nan"));
        QVERIFY(!mm->m_namesPending.contains(file));
    }

    // Covers of songs seen for the first time are in the art cache when the
    // pass is over, one file per album, without a song opened for its row
    void newSongsGetTheirCoversInTheBackground()
    {
        const QString album = "Covers " + QUuid::createUuid().toString(QUuid::Id128).left(8);
        const QString file = album + ".mp3";
        auto mm = taggedLibrary({{file, "One", "Nan", album}}, "\xff\xd8\xff" "picture");
        QSignalSpy duration(mm.get(), &MediaManager::totalDurationChanged);
        QTRY_VERIFY_WITH_TIMEOUT(duration.count() >= 1, 10000);
        waitForBackground(mm.get());
        const QString cover = mm->_cached_art_url_for(mm->_get_album_id(file));
        QVERIFY(!cover.isEmpty());
        QCOMPARE(mm->get_album_art(file), cover);
        QFile::remove(QUrl(cover).toLocalFile());
    }

    // While playing, the position is saved on a timer: a car cuts the power,
    // it does not pause or quit first
    void positionIsSavedWhilePlaying()
    {
        SettingsManager sm;
        auto mm = library({"a.mp3", "zz-periodic.mp3"});
        mm->setSettingsManager(&sm);
        mm->select_playlist(m_playlist);
        QVERIFY(sm.get_last_played_song() != QStringLiteral("zz-periodic.mp3"));
        QVERIFY(!mm->m_positionSaveTimer.isActive());
        QCOMPARE(mm->m_positionSaveTimer.interval(), 10000);

        mm->m_currentIndex = int(mm->m_currentPlaylist.indexOf("zz-periodic.mp3"));
        QVERIFY(mm->m_currentIndex >= 0);
        mm->m_positionSaveTimer.setInterval(40);
        mm->_set_playing_state(true);   // as play_file() does, without a decoder
        QVERIFY(mm->m_positionSaveTimer.isActive());
        QVERIFY(!mm->m_saveStateTimer.isActive());   // not the skip / pause save
        QTRY_COMPARE_WITH_TIMEOUT(sm.get_last_played_song(), QStringLiteral("zz-periodic.mp3"), 3000);

        mm->_set_playing_state(false);
        QVERIFY(!mm->m_positionSaveTimer.isActive());
    }

    // Destroyed while the background pass is reading: it stops and is
    // waited for, nothing is left running against a dead object
    void destroyedMidPassWaitsForTheWorker()
    {
        QList<Song> songs;
        for (int i = 0; i < 300; ++i)
            songs.append({QStringLiteral("gone%1.wav").arg(i), "T", "A", "B"});
        auto mm = taggedLibrary(songs);
        QVERIFY(mm->m_warmRunning);
        const QList<QFuture<void>> work = mm->m_background;
        QVERIFY(!work.isEmpty());
        mm.reset();
        for (const QFuture<void> &f : work)
            QVERIFY(f.isFinished());
    }

    // The song list asks for artist / album / length of every row it shows.
    // While the background pass is reading the playlist, those calls open
    // no file on this thread: placeholders now, the tags when the pass reports
    void rowsOpenNoFileWhileThePassReads()
    {
        QList<Song> songs;
        for (int i = 0; i < 300; ++i)
            songs.append({QStringLiteral("row%1.wav").arg(i, 3, 10, QLatin1Char('0')), "T", "Ann", "First"});
        auto mm = taggedLibrary(songs);
        forgetTags(mm.get(), songs);
        QVERIFY(mm->m_warmRunning);
        QSignalSpy duration(mm.get(), &MediaManager::totalDurationChanged);
        const int gui = MediaManager::s_guiTagReads.load();
        QCOMPARE(mm->get_band(songs.first().file), QStringLiteral("Unknown Artist"));   // not known yet, not read here
        for (int i = 280; i < 300; ++i) {
            const QString f = songs.at(i).file;
            const QString band = mm->get_band(f);
            QVERIFY(band == QStringLiteral("Unknown Artist") || band == QStringLiteral("Ann"));
            mm->get_album(f);
            mm->get_formatted_duration(f);
        }
        QCOMPARE(MediaManager::s_guiTagReads.load(), gui);
        QTRY_VERIFY_WITH_TIMEOUT(duration.count() >= 1, 60000);
        QCOMPARE(mm->get_band(songs.last().file), QStringLiteral("Ann"));
        QCOMPARE(mm->get_album(songs.last().file), QStringLiteral("First"));
        QCOMPARE(mm->get_formatted_duration(songs.last().file), QStringLiteral("0:01"));
        QCOMPARE(MediaManager::s_guiTagReads.load(), gui);
    }

    // The power goes (or the app quits) before the pass has reported: what
    // it read is in the tag store, and the next start reads only the rest.
    // It used to keep nothing until the whole pass was over.
    void anUnfinishedPassKeepsWhatItRead()
    {
        const int n = 300;
        QList<Song> songs;
        // Names of this run's own: the tag store is shared by the cases
        // (and by earlier runs on the same config directory)
        const QString prefix = QStringLiteral("part-") + QUuid::createUuid().toString(QUuid::Id128).left(8);
        const auto kept = [&prefix](const MediaManager &m) {
            int count = 0;
            for (auto it = m.m_metaStore.constBegin(); it != m.m_metaStore.constEnd(); ++it)
                count += it.key().startsWith(prefix) ? 1 : 0;
            return count;
        };
        for (int i = 0; i < n; ++i)
            songs.append({QStringLiteral("%1-%2.wav").arg(prefix).arg(i, 3, 10, QLatin1Char('0')), "T", "Ann", "First"});
        auto mm = taggedLibrary(songs);
        waitForBackground(mm.get());   // the new library's own pass: its reads are not counted
        const int before = MediaManager::s_tagReads.load();
        forgetTags(mm.get(), songs);
        // No event loop runs here: no batch has been delivered when it goes
        QElapsedTimer t;
        t.start();
        while (MediaManager::s_tagReads.load() - before < 60 && t.elapsed() < 20000)
            QThread::msleep(1);
        QCOMPARE(kept(*mm), 0);
        mm.reset();
        const int first = MediaManager::s_tagReads.load() - before;
        QVERIFY2(first >= 60, qPrintable(QString::number(first)));

        auto again = std::make_unique<MediaManager>();
        QCOMPARE(kept(*again), first);   // every tag read was kept
        QSignalSpy duration(again.get(), &MediaManager::totalDurationChanged);
        const int gui = MediaManager::s_guiTagReads.load();
        // This selects the playlist too. Selecting it again would restart the
        // pass, and what it had in hand would be read a second time
        again->set_library_root(m_lib->path());
        QTRY_VERIFY_WITH_TIMEOUT(duration.count() >= 1, 60000);
        waitForBackground(again.get());
        QCOMPARE(MediaManager::s_tagReads.load() - before, n);   // each file once, over the two runs
        QCOMPARE(MediaManager::s_guiTagReads.load(), gui);   // the rest in the background, not at the start
        QCOMPARE(again->get_artist_count(), 1);
    }

private:
    struct Song {
        QString file, title, artist, album;
    };

    // One second of silence as a WAV, with title / artist / album in an
    // ID3v2.4 chunk. Not a RIFF INFO chunk: TagLib 1.x (Ubuntu 22.04, the
    // release builds) reads only ID3v2 from a .wav through FileRef
    // With a `cover`, the tag alone: that is all an .mp3 needs to be read
    static QByteArray wav(const Song &song, const QByteArray &cover = {})
    {
        auto le32 = [](quint32 v) { QByteArray b(4, '\0'); qToLittleEndian(v, b.data()); return b; };
        auto le16 = [](quint16 v) { QByteArray b(2, '\0'); qToLittleEndian(v, b.data()); return b; };
        auto chunk = [&le32](const char *id, QByteArray data) {
            QByteArray c = QByteArray(id, 4) + le32(quint32(data.size())) + data;
            if (data.size() % 2)
                c += '\0';
            return c;
        };
        // ID3v2 sizes are "syncsafe": four bytes of seven bits each
        auto syncsafe = [](quint32 v) {
            QByteArray b(4, '\0');
            for (int i = 3; i >= 0; --i, v >>= 7)
                b[i] = char(v & 0x7f);
            return b;
        };
        auto frame = [&syncsafe](const char *id, const QString &value) {
            const QByteArray data = QByteArray(1, '\x03') + value.toUtf8();   // 3 = UTF-8
            return QByteArray(id, 4) + syncsafe(quint32(data.size())) + QByteArray(2, '\0') + data;
        };
        QByteArray frames = frame("TIT2", song.title) + frame("TPE1", song.artist) + frame("TALB", song.album);
        if (!cover.isEmpty()) {
            const QByteArray data = QByteArray("\x03image/jpeg\0\x03\0", 14) + cover;
            frames += "APIC" + syncsafe(quint32(data.size())) + QByteArray(2, '\0') + data;
        }
        const QByteArray id3 = QByteArray("ID3\x04\x00\x00", 6) + syncsafe(quint32(frames.size())) + frames;
        if (!cover.isEmpty())
            return id3;
        const QByteArray fmt = le16(1) + le16(1) + le32(8000) + le32(8000) + le16(1) + le16(8);
        const QByteArray body = QByteArray("WAVE") + chunk("fmt ", fmt) + chunk("data", QByteArray(8000, '\x80'))
                                + chunk("id3 ", id3);
        return QByteArray("RIFF") + le32(quint32(body.size())) + body;
    }

    // A scanned library with one folder ("Road") of tagged one-second WAVs
    std::unique_ptr<MediaManager> taggedLibrary(const QList<Song> &songs, const QByteArray &cover = {})
    {
        m_lib = std::make_unique<QTemporaryDir>();
        const QDir road(m_lib->filePath("Road"));
        QDir().mkpath(road.path());
        for (const Song &song : songs) {
            QFile f(road.filePath(song.file));
            if (!f.open(QIODevice::WriteOnly))
                qFatal("cannot create %s", qPrintable(f.fileName()));
            f.write(wav(song, cover));
        }
        auto mm = std::make_unique<MediaManager>();
        mm->set_library_root(m_lib->path());
        m_playlist = QStringLiteral("Road");
        mm->select_playlist(m_playlist);
        return mm;
    }

    // Back to a library whose tags are not known, whatever the pass the scan
    // started has read by now: a big one on its first visit, or after the tag
    // store was lost
    static void forgetTags(MediaManager *mm, const QList<Song> &songs)
    {
        for (const Song &song : songs)
            mm->m_metaStore.remove(song.file);
        mm->_clear_metadata_cache();
        mm->invalidate_stats_cache();
        mm->_calculate_all_stats();   // as the song list's bindings do
    }

    static void waitForBackground(MediaManager *mm)
    {
        for (QFuture<void> &f : mm->m_background)
            f.waitForFinished();
    }

    // A scanned library with one folder ("Road") holding `files`
    std::unique_ptr<MediaManager> library(const QStringList &files)
    {
        m_lib = std::make_unique<QTemporaryDir>();
        const QDir road(m_lib->filePath("Road"));
        QDir().mkpath(road.path());
        for (const QString &name : files) {
            QFile f(road.filePath(name));
            if (!f.open(QIODevice::WriteOnly))
                qFatal("cannot create %s", qPrintable(f.fileName()));
            f.write(QByteArray(1, '\0'));
        }
        auto mm = std::make_unique<MediaManager>();
        mm->set_library_root(m_lib->path());
        const QStringList names = mm->get_playlist_names();
        m_playlist = names.contains("Road") ? QStringLiteral("Road") : QString();
        if (m_playlist.isEmpty())
            qWarning() << "no Road playlist after the scan:" << names;
        mm->select_playlist(m_playlist);
        return mm;
    }

    void removeSongs(const QStringList &files)
    {
        for (const QString &name : files)
            QFile::remove(m_lib->filePath("Road/" + name));
    }

    QTemporaryDir m_home;
    std::unique_ptr<QTemporaryDir> m_lib;
    QString m_playlist;
};

QTEST_MAIN(TstMediaManager)
#include "tst_mediamanager.moc"
