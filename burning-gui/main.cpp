#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHash>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QVector>

#include <algorithm>
#include <cstring>
#include <memory>
#include <unistd.h>

namespace {

enum class TrackMode {
    Audio,
    Mode1_2048,
    Mode1_2352,
    Mode2_2336,
    Mode2_2352
};

struct CueImage {
    QString path;
    QString format;
};

struct CueTrack {
    TrackMode mode = TrackMode::Audio;
    QString modeName;
    int fileIndex = -1;
    qint64 index00 = -1;      // file-relative INDEX 00, -1 if absent
    qint64 index01 = -1;      // file-relative INDEX 01
    qint64 pregapCommand = 0; // PREGAP: silence that is NOT stored in any file
};

// Where every track really sits on the disc.  Derived from the CUE exactly the
// way the emulator and a drive see it: the TOC entry of a track is its INDEX 01,
// INDEX 00..INDEX 01 is its pregap.
struct TrackLayout {
    qint64 pregapStart = 0;   // first sector of the track's pregap
    qint64 start = 0;         // INDEX 01 = the LBA a drive reports in the TOC
    qint64 end = 0;           // first sector after the track
    qint64 fileSector01 = 0;  // sector offset of INDEX 01 inside the track's file
    int fileIndex = -1;
    int sectorSize = 0;
};

struct DiscLayout {
    QVector<TrackLayout> tracks;
    qint64 leadOut = 0;
    bool valid = false;
    bool hasInFilePregap = false;  // some track >1 stores its pregap at the head of its own file
    QString error;
};

struct CueInfo {
    QString path;
    QVector<CueImage> images;
    QVector<CueTrack> tracks;
    QString error;
    bool hasPregapOrIndex00 = false;
    DiscLayout layout;
    QVector<qint64> expectedToc;   // REM PCFX_EXPECT_TOC (track starts..., lead-out), if present
    int discId = -1;               // REM PCFX_DISC_ID, if present
    bool requiresShortTrack = false;
    bool comparable = false;
    int sectorSize = 0;
    qint64 sectorCount = 0;
    QString compareImagePath;
};

int sectorSizeForMode(TrackMode mode)
{
    switch (mode) {
    case TrackMode::Mode1_2048:
        return 2048;
    case TrackMode::Mode2_2336:
        return 2336;
    case TrackMode::Audio:
    case TrackMode::Mode1_2352:
    case TrackMode::Mode2_2352:
        return 2352;
    }
    return 0;
}

bool modeFromName(const QString &name, TrackMode *mode)
{
    const QString upper = name.toUpper();
    if (upper == QStringLiteral("AUDIO"))
        *mode = TrackMode::Audio;
    else if (upper == QStringLiteral("MODE1/2048"))
        *mode = TrackMode::Mode1_2048;
    else if (upper == QStringLiteral("MODE1/2352"))
        *mode = TrackMode::Mode1_2352;
    else if (upper == QStringLiteral("MODE2/2336"))
        *mode = TrackMode::Mode2_2336;
    else if (upper == QStringLiteral("MODE2/2352"))
        *mode = TrackMode::Mode2_2352;
    else
        return false;
    return true;
}

bool parseCueTime(const QString &value, qint64 *frames)
{
    const QStringList fields = value.split(QLatin1Char(':'));
    if (fields.size() != 3)
        return false;
    bool okMinute = false;
    bool okSecond = false;
    bool okFrame = false;
    const qint64 minutes = fields.at(0).toLongLong(&okMinute);
    const qint64 seconds = fields.at(1).toLongLong(&okSecond);
    const qint64 frame = fields.at(2).toLongLong(&okFrame);
    if (!okMinute || !okSecond || !okFrame || minutes < 0 || seconds < 0 || seconds >= 60 ||
        frame < 0 || frame >= 75)
        return false;
    *frames = (minutes * 60 + seconds) * 75 + frame;
    return true;
}

bool cueHasTrackShorterThanRedBookMinimum(const CueInfo &cue)
{
    for (qsizetype i = 0; i < cue.tracks.size(); ++i) {
        const CueTrack &track = cue.tracks.at(i);
        if (track.fileIndex < 0 || track.fileIndex >= cue.images.size())
            continue;

        const CueImage &image = cue.images.at(track.fileIndex);
        if (image.format != QStringLiteral("BINARY"))
            continue;

        const int sectorSize = sectorSizeForMode(track.mode);
        const qint64 imageSize = QFileInfo(image.path).size();
        if (sectorSize <= 0 || imageSize <= 0 || imageSize % sectorSize != 0)
            continue;

        qint64 end = imageSize / sectorSize;
        for (qsizetype next = i + 1; next < cue.tracks.size(); ++next) {
            if (cue.tracks.at(next).fileIndex == track.fileIndex) {
                end = cue.tracks.at(next).index01;
                break;
            }
        }

        const qint64 length = end - track.index01;
        if (length > 0 && length < 300)
            return true;
    }
    return false;
}

DiscLayout computeLayout(const CueInfo &cue)
{
    DiscLayout layout;
    qint64 discPos = 0;
    qint64 fileBase = 0;
    qint64 fileEnd = 0;
    int currentFile = -1;
    QVector<qint64> trackFileEnd;

    for (qsizetype i = 0; i < cue.tracks.size(); ++i) {
        const CueTrack &track = cue.tracks.at(i);
        const int sectorSize = sectorSizeForMode(track.mode);
        const CueImage &image = cue.images.at(track.fileIndex);
        const qint64 bytes = QFileInfo(image.path).size();
        if (sectorSize <= 0 || bytes <= 0 || bytes % sectorSize != 0) {
            layout.error = QStringLiteral("%1 is not a whole number of %2-byte sectors.")
                               .arg(QFileInfo(image.path).fileName()).arg(sectorSize);
            return layout;
        }
        const qint64 fileSectors = bytes / sectorSize;
        if (track.fileIndex != currentFile) {
            currentFile = track.fileIndex;
            fileBase = discPos + track.pregapCommand;
            if (i == 0 && track.index01 > 0 && track.pregapCommand <= 0)
                fileBase = -track.index01;   // hidden pregap stored in the first file
            fileEnd = fileBase + fileSectors;
            discPos = fileEnd;
        }
        TrackLayout t;
        t.fileIndex = track.fileIndex;
        t.sectorSize = sectorSize;
        t.fileSector01 = track.index01;
        t.start = fileBase + track.index01;
        const bool hasIndex00 = track.index00 >= 0 && track.index00 <= track.index01;
        t.pregapStart = hasIndex00 ? fileBase + track.index00 : t.start - track.pregapCommand;
        if (i > 0 && hasIndex00 && track.index00 < track.index01)
            layout.hasInFilePregap = true;
        layout.tracks.append(t);
        trackFileEnd.append(fileEnd);
    }
    for (qsizetype i = 0; i < layout.tracks.size(); ++i) {
        TrackLayout &t = layout.tracks[i];
        if (i + 1 < layout.tracks.size() && layout.tracks.at(i + 1).fileIndex == t.fileIndex)
            t.end = layout.tracks.at(i + 1).pregapStart;
        else
            t.end = trackFileEnd.at(i);
        if (t.end <= t.start) {
            layout.error = QStringLiteral("Track %1 has no sectors between INDEX 01 and the next track.")
                               .arg(i + 1);
            return layout;
        }
        if (i > 0 && t.start < layout.tracks.at(i - 1).end) {
            layout.error = QStringLiteral("Track %1 starts before track %2 ends.").arg(i + 1).arg(i);
            return layout;
        }
    }
    layout.leadOut = discPos;
    layout.valid = true;
    return layout;
}

CueInfo readCue(const QString &cuePath)
{
    CueInfo cue;
    cue.path = QFileInfo(cuePath).absoluteFilePath();

    QFile input(cue.path);
    if (!input.open(QIODevice::ReadOnly)) {
        cue.error = QStringLiteral("Could not open the selected CUE file.");
        return cue;
    }
    const QString contents = QString::fromLocal8Bit(input.readAll());

    const QRegularExpression fileExpression(
        QStringLiteral("^\\s*FILE\\s+(?:\"([^\"]+)\"|(\\S+))\\s+"
                       "(BINARY|MOTOROLA|WAVE|AIFF|MP3|FLAC|OGG)\\s*$"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpression trackExpression(
        QStringLiteral("^\\s*TRACK\\s+\\d+\\s+(AUDIO|MODE1/2048|MODE1/2352|"
                       "MODE2/2336|MODE2/2352)\\s*$"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpression indexExpression(
        QStringLiteral("^\\s*INDEX\\s+(\\d+)\\s+(\\d{2}:\\d{2}:\\d{2})\\s*$"),
        QRegularExpression::CaseInsensitiveOption);

    int currentFile = -1;
    int currentTrack = -1;
    const QStringList lines = contents.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        const auto fileMatch = fileExpression.match(line);
        if (fileMatch.hasMatch()) {
            const QString fileName = fileMatch.captured(1).isEmpty()
                                         ? fileMatch.captured(2)
                                         : fileMatch.captured(1);
            const QString fileFormat = fileMatch.captured(3).toUpper();
            QFileInfo imageInfo(fileName);
            if (!imageInfo.isAbsolute())
                imageInfo.setFile(QDir(QFileInfo(cue.path).absolutePath()).filePath(fileName));
            cue.images.append({imageInfo.absoluteFilePath(), fileFormat});
            currentFile = cue.images.size() - 1;
            currentTrack = -1;
            continue;
        }

        const auto trackMatch = trackExpression.match(line);
        if (trackMatch.hasMatch()) {
            if (currentFile < 0) {
                cue.error = QStringLiteral("The CUE file declares a track before its FILE entry.");
                return cue;
            }
            CueTrack track;
            track.modeName = trackMatch.captured(1).toUpper();
            track.fileIndex = currentFile;
            if (!modeFromName(track.modeName, &track.mode)) {
                cue.error = QStringLiteral("The CUE file contains an unsupported track mode.");
                return cue;
            }
            cue.tracks.append(track);
            currentTrack = cue.tracks.size() - 1;
            continue;
        }

        const auto indexMatch = indexExpression.match(line);
        if (indexMatch.hasMatch()) {
            bool ok = false;
            const int indexNumber = indexMatch.captured(1).toInt(&ok);
            qint64 frames = 0;
            if (!ok || !parseCueTime(indexMatch.captured(2), &frames)) {
                cue.error = QStringLiteral("The CUE file contains an invalid INDEX time.");
                return cue;
            }
            if (indexNumber == 0) {
                cue.hasPregapOrIndex00 = true;
                if (currentTrack >= 0)
                    cue.tracks[currentTrack].index00 = frames;
            }
            if (indexNumber == 1 && currentTrack >= 0)
                cue.tracks[currentTrack].index01 = frames;
            continue;
        }

        const QString trimmedLine = line.trimmed();
        if (trimmedLine.startsWith(QStringLiteral("PREGAP"), Qt::CaseInsensitive)) {
            cue.hasPregapOrIndex00 = true;
            qint64 frames = 0;
            if (currentTrack >= 0 &&
                parseCueTime(trimmedLine.mid(6).trimmed(), &frames))
                cue.tracks[currentTrack].pregapCommand = frames;
        } else if (trimmedLine.startsWith(QStringLiteral("REM"), Qt::CaseInsensitive)) {
            const QStringList words = trimmedLine.split(QRegularExpression(QStringLiteral("\\s+")),
                                                        Qt::SkipEmptyParts);
            if (words.size() >= 3 && words.at(1).compare(QStringLiteral("PCFX_EXPECT_TOC"),
                                                         Qt::CaseInsensitive) == 0) {
                for (qsizetype w = 2; w < words.size(); ++w)
                    cue.expectedToc.append(words.at(w).toLongLong());
            } else if (words.size() >= 3 &&
                       words.at(1).compare(QStringLiteral("PCFX_DISC_ID"), Qt::CaseInsensitive) == 0) {
                bool ok = false;
                const int id = words.at(2).toInt(&ok, 16);
                if (ok)
                    cue.discId = id;
            }
        }
    }

    if (cue.images.isEmpty() || cue.tracks.isEmpty()) {
        cue.error = QStringLiteral("The selected file does not contain a usable CUE track layout.");
        return cue;
    }
    for (const CueImage &image : cue.images) {
        if (!QFileInfo::exists(image.path)) {
            cue.error = QStringLiteral("A file referenced by the CUE sheet is missing:\n%1")
                            .arg(image.path);
            return cue;
        }
    }
    for (const CueTrack &track : cue.tracks) {
        if (track.index01 < 0) {
            cue.error = QStringLiteral("At least one track is missing INDEX 01.");
            return cue;
        }
    }
    cue.layout = computeLayout(cue);
    if (!cue.layout.valid) {
        cue.error = cue.layout.error;
        return cue;
    }
    if (!cue.expectedToc.isEmpty()) {
        QVector<qint64> actual;
        for (const TrackLayout &t : cue.layout.tracks)
            actual.append(t.start);
        actual.append(cue.layout.leadOut);
        if (actual != cue.expectedToc) {
            QStringList want, got;
            for (qint64 v : cue.expectedToc) want << QString::number(v);
            for (qint64 v : actual) got << QString::number(v);
            cue.error = QStringLiteral("The CUE's PCFX_EXPECT_TOC line (%1) does not match the track "
                                       "layout computed from its INDEX entries (%2). The image and CUE "
                                       "disagree; do not burn it.")
                            .arg(want.join(QLatin1Char(' ')), got.join(QLatin1Char(' ')));
            return cue;
        }
    }
    cue.requiresShortTrack = cueHasTrackShorterThanRedBookMinimum(cue);

    // A byte comparison needs every referenced file to be a plain BINARY image and
    // the layout to start at LBA 0; everything else still gets a readability pass.
    bool canCompare = cue.layout.valid && !cue.layout.tracks.isEmpty() &&
                      cue.layout.tracks.first().start == 0;
    for (const CueImage &image : cue.images)
        canCompare = canCompare && image.format == QStringLiteral("BINARY");
    if (canCompare) {
        cue.sectorSize = 2352;
        cue.sectorCount = cue.layout.leadOut;
        cue.comparable = cue.sectorCount > 0;
    }
    return cue;
}

QString readSmallFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromLocal8Bit(file.readAll()).trimmed();
}

QString findBackend(const QString &name)
{
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList bundledCandidates = {
        QDir(appDir).filePath(QStringLiteral("backends/%1").arg(name)),
        QDir(appDir).filePath(QStringLiteral("%1").arg(name))};
    for (const QString &candidate : bundledCandidates) {
        if (QFileInfo(candidate).isFile() && QFileInfo(candidate).isExecutable())
            return QFileInfo(candidate).absoluteFilePath();
    }
    return QStandardPaths::findExecutable(name);
}

QString trackDescription(TrackMode mode)
{
    switch (mode) {
    case TrackMode::Audio:
        return QStringLiteral("AUDIO");
    case TrackMode::Mode1_2048:
        return QStringLiteral("MODE1/2048");
    case TrackMode::Mode1_2352:
        return QStringLiteral("MODE1/2352");
    case TrackMode::Mode2_2336:
        return QStringLiteral("MODE2/2336");
    case TrackMode::Mode2_2352:
        return QStringLiteral("MODE2/2352");
    }
    return {};
}

// Compares the disc read back by cdrdao (raw 2352-byte sectors) with the CUE image.
// Only the sectors a drive can address as track data -- INDEX 01 to the end of
// each track -- are compared; pregap sectors are generated by the burner for
// layouts it had to rewrite.
//
// cdrdao read-cd does NOT dump the disc LBA-for-LBA: it leaves out the pregap in
// front of every data track (the RAINBOW disc returns 17185 of 17485 sectors: the
// two 150-sector pregaps are missing).  Data sectors therefore are located by the
// address in their own header (sync + BCD MSF), not by their position in the file.
// Audio has no header; the first track starts at the file start, and a drive's
// read offset (the whole CD-DA stream shifted by some samples) is tolerated, since
// no PC drive reads CD-DA bit-exactly at sector boundaries.
static bool isSyncAt(const QByteArray &sector)
{
    static const char sync[12] = {0, char(0xff), char(0xff), char(0xff), char(0xff), char(0xff),
                                  char(0xff), char(0xff), char(0xff), char(0xff), char(0xff), 0};
    return sector.size() >= 16 && memcmp(sector.constData(), sync, 12) == 0;
}

static qint64 lbaFromHeader(const QByteArray &sector)
{
    auto bcd = [&](int i) { const unsigned char c = static_cast<unsigned char>(sector.at(i));
                            return (c >> 4) * 10 + (c & 15); };
    return (qint64(bcd(12)) * 60 + bcd(13)) * 75 + bcd(14) - 150;
}

static bool compareAudioTrack(QFile &readback, const QByteArray &expected, QString *note)
{
    // Direct comparison first (either sample byte order).
    const qint64 len = expected.size();
    readback.seek(0);
    const QByteArray direct = readback.read(len);
    auto swapped16 = [](const QByteArray &x) {
        QByteArray y = x;
        for (qsizetype i = 0; i + 1 < y.size(); i += 2)
            std::swap(y[i], y[i + 1]);
        return y;
    };
    if (direct == expected || swapped16(direct) == expected)
        return true;

    // Drive read offset: find a non-constant probe from the middle of the expected stream
    // and locate it in the readback; then require the whole interior to agree.
    const qint64 guard = 2 * 2352, window = 2048, maxShift = 4 * 2352;
    if (len < guard * 2 + window)
        return false;
    qint64 probeAt = -1;
    for (qint64 p = len / 2 - (len / 2) % 4; p + window < len - guard; p += window) {
        const QByteArray w = expected.mid(p, window);
        if (w.count(w.at(0)) != window) { probeAt = p; break; }
    }
    if (probeAt < 0)
        return false;
    readback.seek(0);
    const QByteArray region = readback.read(len + 2 * maxShift);
    for (const bool swap : {false, true}) {
        const QByteArray hay = swap ? swapped16(region) : region;
        const qint64 hit = hay.indexOf(expected.mid(probeAt, window), qMax<qint64>(0, probeAt - maxShift));
        if (hit < 0 || qAbs(hit - probeAt) > maxShift)
            continue;
        const qint64 shift = hit - probeAt;
        if (hay.mid(guard + shift, len - 2 * guard) == expected.mid(guard, len - 2 * guard)) {
            *note = QStringLiteral(" (audio track matched with a drive read offset of %1 samples; "
                                   "CD-DA is not read bit-exactly at the edges)").arg(shift / 4);
            return true;
        }
    }
    return false;
}

bool compareDiscReadback(const CueInfo &cue, const QString &readbackPath, QString *details)
{
    if (!cue.comparable) {
        *details = QStringLiteral("Readback completed. This CUE layout was not suitable for "
                                  "a byte-for-byte image comparison.");
        return true;
    }

    QFile readback(readbackPath);
    if (!readback.open(QIODevice::ReadOnly)) {
        *details = QStringLiteral("Readback completed, but the temporary readback file could "
                                  "not be opened for comparison.");
        return false;
    }

    // Where does each disc LBA live in the readback file?
    const bool complete = readback.size() >= cue.layout.leadOut * 2352;
    QHash<qint64, qint64> dataSectorAt;   // LBA -> byte offset, from the sector's own header
    if (!complete) {
        for (qint64 off = 0; off + 2352 <= readback.size(); off += 2352) {
            readback.seek(off);
            const QByteArray head = readback.read(16);
            if (isSyncAt(head) && (head.at(15) == 1 || head.at(15) == 2))
                dataSectorAt.insert(lbaFromHeader(head), off);
        }
    }

    qint64 compared = 0;
    QString note;
    for (qsizetype ti = 0; ti < cue.tracks.size(); ++ti) {
        const CueTrack &track = cue.tracks.at(ti);
        const TrackLayout &tl = cue.layout.tracks.at(ti);
        QFile source(cue.images.at(track.fileIndex).path);
        if (!source.open(QIODevice::ReadOnly)) {
            *details = QStringLiteral("Could not open an image file for comparison.");
            return false;
        }
        if (!source.seek(tl.fileSector01 * tl.sectorSize)) {
            *details = QStringLiteral("Could not seek in an image file for comparison.");
            return false;
        }

        if (track.mode == TrackMode::Audio) {
            if (!complete && ti != 0) {
                *details = QStringLiteral("The drive returned %1 of %2 sectors and audio track %3 "
                                          "is not the first track, so it cannot be located.")
                               .arg(readback.size() / 2352).arg(cue.layout.leadOut).arg(ti + 1);
                return false;
            }
            const QByteArray expected = source.read((tl.end - tl.start) * tl.sectorSize);
            // compareAudioTrack reads from the start of the file it is given; a later audio
            // track of a full dump is copied out first.
            if (ti != 0) {
                QTemporaryDir tmp;
                QFile part(tmp.filePath(QStringLiteral("audio.raw")));
                if (!part.open(QIODevice::ReadWrite)) { *details = QStringLiteral("No temp space."); return false; }
                readback.seek(tl.start * 2352);
                part.write(readback.read(expected.size() + 8 * 2352));
                part.seek(0);
                if (!compareAudioTrack(part, expected, &note)) {
                    *details = QStringLiteral("Audio track %1 on the disc differs from the image.").arg(ti + 1);
                    return false;
                }
            } else if (!compareAudioTrack(readback, expected, &note)) {
                *details = QStringLiteral("Audio track %1 on the disc differs from the image.").arg(ti + 1);
                return false;
            }
            compared += tl.end - tl.start;
            continue;
        }

        for (qint64 lba = tl.start; lba < tl.end; ++lba) {
            const QByteArray expected = source.read(tl.sectorSize);
            qint64 offset = lba * 2352;
            if (!complete) {
                const auto it = dataSectorAt.constFind(lba);
                if (it == dataSectorAt.constEnd()) {
                    *details = QStringLiteral("LBA %1 (track %2) is missing from the readback: the "
                                              "drive returned %3 of %4 sectors and none carries "
                                              "that address.").arg(lba).arg(ti + 1)
                                   .arg(readback.size() / 2352).arg(cue.layout.leadOut);
                    return false;
                }
                offset = it.value();
            }
            readback.seek(offset);
            const QByteArray actual = readback.read(2352);
            if (expected.size() != tl.sectorSize || actual.size() != 2352) {
                *details = QStringLiteral("Incomplete sector at LBA %1 while verifying.").arg(lba);
                return false;
            }
            int actualOffset = 0;
            int bytesToCompare = 2352;
            if (track.mode == TrackMode::Mode1_2048) {
                actualOffset = 16;
                bytesToCompare = 2048;
            } else if (track.mode == TrackMode::Mode2_2336) {
                actualOffset = 16;
                bytesToCompare = 2336;
            }
            for (int byte = 0; byte < bytesToCompare; ++byte) {
                if (expected.at(byte) != actual.at(actualOffset + byte)) {
                    *details = QStringLiteral("Readback differs from the image at LBA %1, byte %2 "
                                              "(track %3, %4). The disc does not contain what the "
                                              "image says.")
                                   .arg(lba).arg(byte).arg(ti + 1).arg(trackDescription(track.mode));
                    return false;
                }
            }
            ++compared;
        }
    }
    *details = QStringLiteral("The disc read back successfully and all %1 track-data sectors "
                              "(INDEX 01 onward, every track) matched the image.%2%3")
                   .arg(compared)
                   .arg(complete ? QString() :
                        QStringLiteral(" The drive left out %1 pregap sectors, which are not compared.")
                            .arg(cue.layout.leadOut - readback.size() / 2352))
                   .arg(note);
    return true;
}

// ---- TOC verification ------------------------------------------------------
// `cdrecord -toc` prints one line per track:
//   track:   2 lba:       600 (     2400) 00:10:00 adr: 1 control: 4 mode: 1
// and `track:lout lba: ...` for the lead-out.
struct TocEntry { QString track; qint64 lba = 0; int control = -1; int mode = -99; };

QVector<TocEntry> parseCdrecordToc(const QString &output)
{
    static const QRegularExpression re(
        QStringLiteral(R"(^\s*track:\s*(\d+|lout)\s+lba:\s*(-?\d+).*?control:\s*(\d+)\s+mode:\s*(-?\d+))"));
    QVector<TocEntry> toc;
    for (const QString &line : output.split(QLatin1Char('\n'))) {
        const auto m = re.match(line);
        if (!m.hasMatch())
            continue;
        TocEntry e;
        e.track = m.captured(1);
        e.lba = m.captured(2).toLongLong();
        e.control = m.captured(3).toInt();
        e.mode = m.captured(4).toInt();
        toc.append(e);
    }
    return toc;
}

// Returns true when the TOC a drive reads from the written disc is the one the
// CUE describes.  `report` receives a human-readable table either way.
bool checkWrittenToc(const CueInfo &cue, const QString &tocOutput, QString *report)
{
    const QVector<TocEntry> toc = parseCdrecordToc(tocOutput);
    QStringList lines;
    bool ok = true;
    if (toc.size() != cue.tracks.size() + 1) {
        *report = QStringLiteral("Could not read a %1-track TOC from the disc (found %2 entries).")
                      .arg(cue.tracks.size()).arg(toc.size());
        return false;
    }
    lines << QStringLiteral("Track   expected LBA   disc LBA   type");
    for (qsizetype i = 0; i < cue.tracks.size(); ++i) {
        const qint64 want = cue.layout.tracks.at(i).start;
        const TocEntry &got = toc.at(i);
        const bool wantData = cue.tracks.at(i).mode != TrackMode::Audio;
        const bool gotData = (got.control & 4) != 0;
        const bool match = got.lba == want && wantData == gotData;
        ok = ok && match;
        lines << QStringLiteral("%1   %2   %3   %4%5")
                     .arg(i + 1, 5).arg(want, 12).arg(got.lba, 10)
                     .arg(gotData ? QStringLiteral("data") : QStringLiteral("audio"))
                     .arg(match ? QString() : QStringLiteral("   <-- MISMATCH"));
    }
    const bool outMatch = toc.last().lba == cue.layout.leadOut;
    ok = ok && outMatch;
    lines << QStringLiteral("  lout   %1   %2%3").arg(cue.layout.leadOut, 12).arg(toc.last().lba, 10)
                 .arg(outMatch ? QString() : QStringLiteral("   <-- MISMATCH"));
    *report = lines.join(QLatin1Char('\n'));
    return ok;
}

// cdrecord reads INDEX 00 in a track's own FILE as "the previous track's data
// includes this pregap" (TI_PREGAP) and puts the TOC entry at the START of the
// pregap -- measured on a real burn: Track 2 landed at LBA 375 instead of 600
// and the PC-FX BIOS found only silence where the boot sector must be.  Rewrite
// such layouts with one trimmed file per track starting at INDEX 01 and an
// explicit PREGAP, which cdrecord does honour.  The pregap sectors themselves
// are generated by the drive; the BIOS never reads them.
bool writeCdrecordCue(const CueInfo &cue, const QString &dirPath, QString *newCuePath, QString *error)
{
    QString text;
    for (qsizetype i = 0; i < cue.tracks.size(); ++i) {
        const CueTrack &track = cue.tracks.at(i);
        const TrackLayout &tl = cue.layout.tracks.at(i);
        const QString name = QStringLiteral("track%1.bin").arg(i + 1, 2, 10, QLatin1Char('0'));
        QFile source(cue.images.at(track.fileIndex).path);
        QFile target(QDir(dirPath).filePath(name));
        const QString absoluteName = QFileInfo(target).absoluteFilePath();  // cdrecord resolves names against its cwd
        if (!source.open(QIODevice::ReadOnly) || !target.open(QIODevice::WriteOnly)) {
            *error = QStringLiteral("Could not stage %1 for burning.").arg(name);
            return false;
        }
        source.seek(tl.fileSector01 * tl.sectorSize);
        qint64 remaining = (tl.end - tl.start) * tl.sectorSize;
        while (remaining > 0) {
            const QByteArray chunk = source.read(qMin<qint64>(remaining, 1 << 20));
            if (chunk.isEmpty() || target.write(chunk) != chunk.size()) {
                *error = QStringLiteral("Could not copy track %1 data while staging.").arg(i + 1);
                return false;
            }
            remaining -= chunk.size();
        }
        const qint64 pregap = i == 0 ? 0 : tl.start - tl.pregapStart;
        auto msf = [](qint64 f) {
            return QStringLiteral("%1:%2:%3").arg(f / 4500, 2, 10, QLatin1Char('0'))
                .arg((f / 75) % 60, 2, 10, QLatin1Char('0')).arg(f % 75, 2, 10, QLatin1Char('0'));
        };
        text += QStringLiteral("FILE \"%1\" BINARY\n  TRACK %2 %3\n").arg(absoluteName)
                    .arg(i + 1, 2, 10, QLatin1Char('0')).arg(track.modeName);
        if (pregap > 0)
            text += QStringLiteral("    PREGAP %1\n").arg(msf(pregap));
        text += QStringLiteral("    INDEX 01 00:00:00\n");
    }
    QFile cueFile(QDir(dirPath).filePath(QStringLiteral("burn.cue")));
    if (!cueFile.open(QIODevice::WriteOnly) || cueFile.write(text.toLocal8Bit()) < 0) {
        *error = QStringLiteral("Could not write the staged CUE sheet.");
        return false;
    }
    *newCuePath = cueFile.fileName();
    return true;
}

} // namespace

class BurnerWindow final : public QMainWindow {
public:
    explicit BurnerWindow(QWidget *parent = nullptr)
        : QMainWindow(parent)
    {
        setWindowTitle(QStringLiteral("PC Engine / PC-FX Disc Burner"));
        setMinimumSize(560, 650);
        resize(720, 760);
        buildUi();
        applyStyle();

        connect(m_selectButton, &QPushButton::clicked, this, [this] { chooseCue(); });
        connect(m_burnButton, &QPushButton::clicked, this, [this] { beginBurn(); });
        connect(m_driveCombo, &QComboBox::currentIndexChanged, this,
                [this](int) { updateBurnButton(); });

        auto *driveTimer = new QTimer(this);
        connect(driveTimer, &QTimer::timeout, this, [this] { refreshDrives(); });
        driveTimer->start(3000);
        refreshDrives();
        appendLog(QStringLiteral("Choose a CUE sheet and insert a blank CD-R into the selected drive."));
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        QWidget *dropWidget = qobject_cast<QWidget *>(watched);
        const bool isDropTarget = watched == m_dropCard || watched == centralWidget() ||
                                  (dropWidget && m_dropCard->isAncestorOf(dropWidget));
        if (!isDropTarget || m_busy)
            return QMainWindow::eventFilter(watched, event);

        if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove) {
            auto *dropEvent = static_cast<QDropEvent *>(event);
            if (!cuePathFromMimeData(dropEvent->mimeData()).isEmpty()) {
                dropEvent->setDropAction(Qt::CopyAction);
                dropEvent->accept();
                return true;
            }
        } else if (event->type() == QEvent::Drop) {
            auto *dropEvent = static_cast<QDropEvent *>(event);
            const QString cuePath = cuePathFromMimeData(dropEvent->mimeData());
            if (!cuePath.isEmpty()) {
                dropEvent->setDropAction(Qt::CopyAction);
                dropEvent->accept();
                loadCue(cuePath);
                return true;
            }
        }
        return QMainWindow::eventFilter(watched, event);
    }

    void closeEvent(QCloseEvent *event) override
    {
        if (m_busy) {
            QMessageBox::warning(this, QStringLiteral("Burn in progress"),
                                 QStringLiteral("The active operation is still running. Closing "
                                                "the application could interrupt a disc write."));
            event->ignore();
            return;
        }
        event->accept();
    }

private:
    enum class Stage {
        None,
        ShowToc,
        ReadTest,
        Simulate,
        ResetDrive,
        MediaCheck,
        Burn,
        TocCheck,
        Verify,
        Eject
    };

    void buildUi()
    {
        auto *central = new QWidget(this);
        central->setAcceptDrops(true);
        central->installEventFilter(this);
        auto *outer = new QVBoxLayout(central);
        outer->setContentsMargins(24, 20, 24, 20);
        outer->addStretch(1);

        auto *card = new QFrame(central);
        m_dropCard = card;
        card->setObjectName(QStringLiteral("Card"));
        card->setAcceptDrops(true);
        card->installEventFilter(this);
        card->setMaximumWidth(640);
        auto *layout = new QVBoxLayout(card);
        layout->setContentsMargins(32, 30, 32, 28);
        layout->setSpacing(16);

        auto *title = new QLabel(QStringLiteral("PC Engine / PC-FX Disc Burner"), card);
        title->setObjectName(QStringLiteral("Title"));
        title->setAlignment(Qt::AlignCenter);
        auto *subtitle = new QLabel(QStringLiteral("Burn homebrew CUE sheets in disc-at-once mode"), card);
        subtitle->setObjectName(QStringLiteral("Subtitle"));
        subtitle->setAlignment(Qt::AlignCenter);

        m_selectButton = new QPushButton(QStringLiteral("Select your game dump disc"), card);
        m_selectButton->setObjectName(QStringLiteral("SelectButton"));
        m_selectButton->setMinimumHeight(62);
        m_selectedFile = new QLabel(QStringLiteral("No CUE file selected\nDrop a .cue file anywhere in this panel"), card);
        m_selectedFile->setObjectName(QStringLiteral("SelectedFile"));
        m_selectedFile->setAlignment(Qt::AlignCenter);
        m_selectedFile->setWordWrap(true);

        auto *driveLabel = new QLabel(QStringLiteral("Disc drive"), card);
        driveLabel->setObjectName(QStringLiteral("FieldLabel"));
        m_driveCombo = new QComboBox(card);
        m_driveCombo->setMinimumHeight(42);
        m_driveMessage = new QLabel(QStringLiteral("Searching for optical drives…"), card);
        m_driveMessage->setObjectName(QStringLiteral("Hint"));

        auto *driveRow = new QHBoxLayout;
        driveRow->setSpacing(10);
        driveRow->addWidget(m_driveCombo, 1);
        layout->addWidget(title);
        layout->addWidget(subtitle);
        layout->addSpacing(4);
        layout->addWidget(m_selectButton);
        layout->addWidget(m_selectedFile);
        layout->addWidget(driveLabel);
        layout->addLayout(driveRow);
        layout->addWidget(m_driveMessage);

        auto *settingsRow = new QHBoxLayout;
        settingsRow->setSpacing(14);
        auto *speedColumn = new QVBoxLayout;
        auto *speedLabel = new QLabel(QStringLiteral("Write speed"), card);
        speedLabel->setObjectName(QStringLiteral("FieldLabel"));
        m_speedCombo = new QComboBox(card);
        m_speedCombo->addItem(QStringLiteral("4x"), 4);
        m_speedCombo->addItem(QStringLiteral("8x"), 8);
        m_speedCombo->addItem(QStringLiteral("16x"), 16);
        m_speedCombo->addItem(QStringLiteral("24x"), 24);
        m_speedCombo->addItem(QStringLiteral("32x"), 32);
        m_speedCombo->setCurrentIndex(2);
        m_speedCombo->setMinimumHeight(42);
        speedColumn->addWidget(speedLabel);
        speedColumn->addWidget(m_speedCombo);

        auto *driverColumn = new QVBoxLayout;
        auto *driverLabel = new QLabel(QStringLiteral("Cdrdao driver"), card);
        driverLabel->setObjectName(QStringLiteral("FieldLabel"));
        m_driverCombo = new QComboBox(card);
        m_driverCombo->addItem(QStringLiteral("generic-mmc"), QStringLiteral("generic-mmc"));
        m_driverCombo->addItem(QStringLiteral("generic-mmc-raw"), QStringLiteral("generic-mmc-raw"));
        m_driverCombo->setMinimumHeight(42);
        driverColumn->addWidget(driverLabel);
        driverColumn->addWidget(m_driverCombo);

        settingsRow->addLayout(speedColumn, 1);
        settingsRow->addLayout(driverColumn, 1);
        layout->addLayout(settingsRow);

        auto *checks = new QHBoxLayout;
        checks->setSpacing(28);
        m_simulateCheck = new QCheckBox(QStringLiteral("Simulated"), card);
        m_simulateCheck->setToolTip(
            QStringLiteral("Run a cdrecord dummy pass first. Most CD writers do not support "
                           "dummy mode in RAW96R; use only sacrificial rewritable media for "
                           "these simulations."));
        m_verifyCheck = new QCheckBox(QStringLiteral("Verify disc"), card);
        m_verifyCheck->setToolTip(QStringLiteral("Read the disc back after burning and compare it with the image when possible."));
        m_tocCheck = new QCheckBox(QStringLiteral("Check disc layout"), card);
        m_tocCheck->setChecked(true);
        m_tocCheck->setToolTip(QStringLiteral(
            "After burning, read the disc's TOC and compare every track start with the CUE. "
            "A PC-FX disc only boots if its data track starts exactly where the CUE says."));
        checks->addWidget(m_simulateCheck);
        checks->addWidget(m_tocCheck);
        checks->addWidget(m_verifyCheck);
        checks->addStretch(1);
        layout->addLayout(checks);

        m_burnButton = new QPushButton(QStringLiteral("Burn disc"), card);
        m_burnButton->setObjectName(QStringLiteral("BurnButton"));
        m_burnButton->setMinimumHeight(58);
        m_burnButton->setEnabled(false);
        layout->addWidget(m_burnButton);

        m_statusLabel = new QLabel(QStringLiteral("Ready"), card);
        m_statusLabel->setObjectName(QStringLiteral("Status"));
        m_statusLabel->setWordWrap(true);
        m_statusLabel->setAlignment(Qt::AlignCenter);
        m_progress = new QProgressBar(card);
        m_progress->setTextVisible(false);
        m_progress->setRange(0, 0);
        m_progress->setMaximumHeight(5);
        m_progress->hide();
        layout->addWidget(m_statusLabel);
        layout->addWidget(m_progress);

        m_log = new QPlainTextEdit(card);
        m_log->setObjectName(QStringLiteral("Log"));
        m_log->setReadOnly(true);
        m_log->setMaximumBlockCount(400);
        m_log->setMinimumHeight(110);
        m_log->setPlaceholderText(QStringLiteral("Burn progress and drive messages appear here."));
        layout->addWidget(m_log);

        auto *centerRow = new QHBoxLayout;
        centerRow->addStretch(1);
        centerRow->addWidget(card);
        centerRow->addStretch(1);
        outer->addLayout(centerRow, 0);
        outer->addStretch(1);
        setCentralWidget(central);

        const auto dropChildren = m_dropCard->findChildren<QWidget *>();
        for (QWidget *child : dropChildren) {
            child->setAcceptDrops(true);
            child->installEventFilter(this);
        }

        connect(&m_process, &QProcess::readyReadStandardOutput, this,
                [this] { appendProcessOutput(m_process.readAllStandardOutput()); });
        connect(&m_process, &QProcess::readyReadStandardError, this,
                [this] { appendProcessOutput(m_process.readAllStandardError()); });
        connect(&m_process, &QProcess::finished, this,
                [this](int code, QProcess::ExitStatus status) { processFinished(code, status); });
        connect(&m_process, &QProcess::errorOccurred, this,
                [this](QProcess::ProcessError error) {
                    if (error == QProcess::FailedToStart) {
                        appendLog(QStringLiteral("Could not start the requested burning tool."));
                        finishJob(false, QStringLiteral("Could not start a required program."));
                    }
                });
    }

    void applyStyle()
    {
        setStyleSheet(QStringLiteral(R"(
            QMainWindow { background: #111827; }
            QFrame#Card { background: #1d2939; border: 1px solid #334155; border-radius: 18px; }
            QLabel { color: #e5edf7; }
            QLabel#Title { font-size: 25px; font-weight: 700; }
            QLabel#Subtitle, QLabel#Hint { color: #a7b5c8; }
            QLabel#SelectedFile { color: #91a6bd; font-size: 12px; }
            QLabel#FieldLabel { color: #c5d1df; font-weight: 600; }
            QLabel#Status { color: #dce6f2; }
            QPushButton { color: #edf4fb; border: 1px solid #40536b; border-radius: 10px;
                          background: #26364a; padding: 10px 16px; font-weight: 600; }
            QPushButton:hover { background: #30445d; }
            QPushButton:pressed { background: #1e2d40; }
            QPushButton#SelectButton { font-size: 16px; background: #23364c; }
            QPushButton#SelectButton:hover { background: #2e4864; }
            QPushButton#BurnButton { color: white; background: #c24136; border: none;
                                     font-size: 18px; font-weight: 700; }
            QPushButton#BurnButton:hover { background: #dc4d40; }
            QPushButton#BurnButton:disabled { color: #9ba7b6; background: #465365; }
            QComboBox { color: #edf4fb; background: #172333; border: 1px solid #40536b;
                        border-radius: 8px; padding: 8px 10px; }
            QComboBox QAbstractItemView { color: #edf4fb; background: #172333;
                                          selection-background-color: #375577; }
            QCheckBox { color: #dce6f2; spacing: 9px; }
            QCheckBox::indicator { width: 18px; height: 18px; }
            QProgressBar { border: 0; background: #334155; border-radius: 2px; }
            QProgressBar::chunk { background: #52a4d9; border-radius: 2px; }
            QPlainTextEdit#Log { color: #d1dce8; background: #121c29; border: 1px solid #334155;
                                 border-radius: 8px; padding: 8px; font-family: monospace; font-size: 11px; }
        )"));
    }

    void chooseCue()
    {
        const QString file = QFileDialog::getOpenFileName(
            this, QStringLiteral("Select your game dump disc"), QDir::homePath(),
            QStringLiteral("CUE sheets (*.cue);;All files (*)"));
        if (file.isEmpty())
            return;
        loadCue(file);
    }

    QString cuePathFromMimeData(const QMimeData *mimeData) const
    {
        if (!mimeData || !mimeData->hasUrls() || mimeData->urls().size() != 1)
            return {};
        const QUrl url = mimeData->urls().constFirst();
        if (!url.isLocalFile())
            return {};
        const QFileInfo fileInfo(url.toLocalFile());
        if (!fileInfo.isFile() || fileInfo.suffix().compare(QStringLiteral("cue"),
                                                            Qt::CaseInsensitive) != 0)
            return {};
        return fileInfo.absoluteFilePath();
    }

    void loadCue(const QString &file)
    {
        if (QFileInfo(file).suffix().compare(QStringLiteral("cue"), Qt::CaseInsensitive) != 0) {
            QMessageBox::warning(this, QStringLiteral("Select a CUE sheet"),
                                 QStringLiteral("Choose a .cue file for the disc layout."));
            return;
        }
        m_cuePath = QFileInfo(file).absoluteFilePath();
        m_selectedFile->setText(QFileInfo(m_cuePath).fileName() + QStringLiteral("\n") + m_cuePath);
        const CueInfo cue = readCue(m_cuePath);
        m_driverOptionActive = cue.error.isEmpty() && !cue.requiresShortTrack &&
                               cdrdaoCanUseCue(cue) &&
                               !findBackend(QStringLiteral("cdrdao")).isEmpty();
        if (!cue.error.isEmpty()) {
            appendLog(cue.error);
            m_statusLabel->setText(QStringLiteral("CUE file needs attention"));
        } else {
            m_statusLabel->setText(QStringLiteral("CUE selected — ready to burn"));
            appendLog(QStringLiteral("Selected: %1 (%2 track(s))")
                          .arg(QFileInfo(m_cuePath).fileName())
                          .arg(cue.tracks.size()));
            if (cue.layout.hasInFilePregap) {
                appendLog(QStringLiteral("This layout needs a rewritten pregap, so it will be written with "
                                         "cdrecord -raw96r. Measured on the HL-DT-ST GGC-H20L: SAO hangs for "
                                         "200 s on the first data write after the audio track (laser-off and "
                                         "real), raw96r completes. Use a blank disc."));
            }
        }
        updateBurnButton();
    }

    void refreshDrives()
    {
        if (m_busy)
            return;
        const QString previous = m_driveCombo->currentData().toString();
        QStringList devices;
        QDir sysBlock(QStringLiteral("/sys/class/block"));
        const QStringList entries = sysBlock.entryList({QStringLiteral("sr*")},
                                                        QDir::Dirs | QDir::System | QDir::NoDotAndDotDot,
                                                        QDir::Name);
        for (const QString &entry : entries) {
            const QString devicePath = QStringLiteral("/dev/") + entry;
            if (!QFileInfo::exists(devicePath))
                continue;
            devices.append(devicePath);
        }

        m_driveCombo->blockSignals(true);
        m_driveCombo->clear();
        for (const QString &devicePath : devices) {
            const QString blockName = QFileInfo(devicePath).fileName();
            const QString model = readSmallFile(QStringLiteral("/sys/class/block/%1/device/model")
                                                    .arg(blockName));
            const QString vendor = readSmallFile(QStringLiteral("/sys/class/block/%1/device/vendor")
                                                     .arg(blockName));
            QString label = model;
            if (!vendor.isEmpty() && !model.contains(vendor, Qt::CaseInsensitive))
                label = vendor + QLatin1Char(' ') + model;
            if (label.isEmpty())
                label = QStringLiteral("Optical drive");
            m_driveCombo->addItem(QStringLiteral("%1  (%2)").arg(label, devicePath), devicePath);
        }
        const int previousIndex = m_driveCombo->findData(previous);
        if (previousIndex >= 0)
            m_driveCombo->setCurrentIndex(previousIndex);
        m_driveCombo->blockSignals(false);

        const bool hasDrive = !devices.isEmpty();
        m_driveCombo->setEnabled(hasDrive);
        m_driveMessage->setText(hasDrive ? QStringLiteral("Optical drive detected")
                                         : QStringLiteral("No optical drive detected"));
        updateBurnButton();
    }

    void updateBurnButton()
    {
        const bool hasDrive = !m_driveCombo->currentData().toString().isEmpty();
        const bool hasCue = !m_cuePath.isEmpty() && QFileInfo::exists(m_cuePath);
        m_burnButton->setEnabled(!m_busy && hasCue && hasDrive);
        m_selectButton->setEnabled(!m_busy);
        m_driveCombo->setEnabled(!m_busy && m_driveCombo->count() > 0);
        m_speedCombo->setEnabled(!m_busy);
        m_driverCombo->setEnabled(!m_busy && m_driverOptionActive);
        m_simulateCheck->setEnabled(!m_busy);
        m_verifyCheck->setEnabled(!m_busy);
        m_tocCheck->setEnabled(!m_busy);
    }

    void beginBurn()
    {
        if (m_busy)
            return;
        m_rawSimulationResetPending = false;
        m_cue = readCue(m_cuePath);
        m_useRaw96r = m_cue.requiresShortTrack;
        if (!m_cue.error.isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("CUE sheet error"), m_cue.error);
            updateBurnButton();
            return;
        }

        m_device = m_driveCombo->currentData().toString();
        m_cdrdao = findBackend(QStringLiteral("cdrdao"));
        m_cdrecord = findBackend(QStringLiteral("cdrecord"));
        m_readcd = findBackend(QStringLiteral("readcd"));
        m_useCdrdao = m_cdrdao.isEmpty()
                           ? false
                           : !m_cue.requiresShortTrack && cdrdaoCanUseCue(m_cue);
        if (m_cdrdao.isEmpty() && !m_cdrecord.isEmpty())
            m_useCdrdao = false;
        m_driverOptionActive = m_useCdrdao;
        if ((m_useCdrdao && m_cdrdao.isEmpty()) || (!m_useCdrdao && m_cdrecord.isEmpty())) {
            QMessageBox::critical(
                this, QStringLiteral("Burning tool not found"),
                QStringLiteral("Install cdrdao for standard CUE sheets and cdrecord for mixed "
                               "MODE1/MODE2 CUE sheets. The application checks next to itself "
                               "and then searches PATH."));
            return;
        }
        if (m_verifyCheck->isChecked() && m_cdrdao.isEmpty()) {
            QMessageBox::critical(this, QStringLiteral("Readback tool not found"),
                                  QStringLiteral("Verify disc requires the readcd utility."));
            return;
        }

        m_speed = m_speedCombo->currentData().toInt();
        m_driver = m_driverCombo->currentData().toString();
        const QString backendName = m_useCdrdao ? QStringLiteral("cdrdao") : QStringLiteral("cdrecord");
        const QString simulationDescription =
            m_simulateCheck->isChecked() ? QStringLiteral("yes") : QStringLiteral("no");
        QString details = QStringLiteral("Image: %1\nDrive: %2\nBackend: %3\nSpeed: %4x\n"
                                         "Simulation: %5\nVerify after burn: %6")
                              .arg(QFileInfo(m_cue.path).fileName(), m_device, backendName)
                              .arg(m_speed)
                              .arg(simulationDescription)
                              .arg(m_verifyCheck->isChecked() ? QStringLiteral("yes") : QStringLiteral("no"));
        if (m_cue.requiresShortTrack) {
            details += QStringLiteral(
                "\n\nA track is shorter than four seconds. cdrecord will use -raw96r "
                "and -shorttrack to preserve the CUE positions. Simulation runs only when "
                "the Simulated box is checked. CDRtools warns that most CD writers do not "
                "support dummy mode in RAW mode; if you choose to simulate, use sacrificial "
                "rewritable media and a fresh blank CD-R for the actual burn.");
        }
        const auto answer = QMessageBox::question(
            this, QStringLiteral("Confirm disc burn"),
            details + QStringLiteral("\n\nBurning writes to the blank disc in this drive."),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
        if (answer != QMessageBox::Yes)
            return;

        m_busy = true;
        m_log->clear();
        updateBurnButton();
        if (m_useCdrdao) {
            appendLog(QStringLiteral("Cdrdao will handle this CUE sheet."));
            startStage(Stage::ShowToc, m_cdrdao, {QStringLiteral("show-toc"), m_cue.path}, false,
                       QStringLiteral("Checking the disc layout…"));
        } else {
            if (!prepareCdrecordCue())
                return;
            appendLog(QStringLiteral("Using cdrecord's CUE backend for this track layout."));
            if (m_cue.requiresShortTrack)
                appendLog(QStringLiteral("Short track detected; using -raw96r -shorttrack and "
                                         "running a dummy simulation only when selected."));
            if (m_cue.tracks.size() > 0) {
                bool hasMode1 = false;
                bool hasMode2 = false;
                for (const CueTrack &track : m_cue.tracks) {
                    hasMode1 |= track.mode == TrackMode::Mode1_2048 || track.mode == TrackMode::Mode1_2352;
                    hasMode2 |= track.mode == TrackMode::Mode2_2336 || track.mode == TrackMode::Mode2_2352;
                }
                if (hasMode1 && hasMode2)
                    appendLog(QStringLiteral("Mixed MODE1/MODE2 CUE detected; cdrdao cannot encode "
                                             "this track-mode mix."));
            }
            startSimulationOrBurn();
        }
    }

    static bool cdrdaoCanUseCue(const CueInfo &cue)
    {
        if (cue.images.size() != 1)
            return false;
        int dataFamily = 0;
        for (const CueTrack &track : cue.tracks) {
            int family = 0;
            if (track.mode == TrackMode::Mode1_2048 || track.mode == TrackMode::Mode1_2352)
                family = 1;
            else if (track.mode == TrackMode::Mode2_2336 || track.mode == TrackMode::Mode2_2352)
                family = 2;
            if (family != 0) {
                if (dataFamily != 0 && dataFamily != family)
                    return false;
                dataFamily = family;
            }
        }
        return true;
    }

    bool postBurnChecks() const { return m_verifyCheck->isChecked() || m_tocCheck->isChecked(); }

    // Hands cdrecord a CUE it interprets the way the CUE author meant.
    bool prepareCdrecordCue()
    {
        m_burnCuePath.clear();
        m_stagedCue.reset();
        if (!m_cue.layout.hasInFilePregap)
            return true;
        m_stagedCue = std::make_unique<QTemporaryDir>(
            QDir::temp().filePath(QStringLiteral("pce-disc-burn-cue-XXXXXX")));
        // SAO audio->data with raw sectors hung the drive on real media and in a laser-off pass;
        // raw96r (cdrecord encodes every sector and the subcode itself) completed that same pass.
        m_useRaw96r = true;
        if (m_speed > 4)
            appendLog(QStringLiteral("Raw96R writing is limited to 4x for this layout: the drive's raw lead-in "
                                     "failed with a spindle servo error at 16x, while the laser-off pass at 4x "
                                     "completed."));
        QString error;
        if (!m_stagedCue->isValid() || !writeCdrecordCue(m_cue, m_stagedCue->path(), &m_burnCuePath, &error)) {
            finishJob(false, error.isEmpty() ? QStringLiteral("Could not stage the CUE for cdrecord.") : error);
            return false;
        }
        QFile::setPermissions(m_stagedCue->path(),
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
                                  QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                                  QFileDevice::ReadOther | QFileDevice::ExeOther);
        appendLog(QStringLiteral("This CUE keeps a track's pregap at the head of the track's own file "
                                 "(INDEX 00). cdrecord misreads that and would move the track start into "
                                 "the pregap, so the layout was rewritten with one file per track, "
                                 "starting at INDEX 01, plus an explicit PREGAP:"));
        for (qsizetype i = 0; i < m_cue.tracks.size(); ++i) {
            const TrackLayout &t = m_cue.layout.tracks.at(i);
            appendLog(QStringLiteral("  track %1: INDEX 01 at LBA %2, pregap %3 sectors")
                          .arg(i + 1).arg(t.start).arg(i == 0 ? 0 : t.start - t.pregapStart));
        }
        return true;
    }

    void startSimulationOrBurn()
    {
        if (m_simulateCheck->isChecked()) {
            if (m_useCdrdao) {
                QStringList args = {QStringLiteral("simulate"), QStringLiteral("--device"), m_device,
                                    QStringLiteral("--driver"), m_driver,
                                    QStringLiteral("--speed"), QString::number(m_speed),
                                    QStringLiteral("--swap"), QStringLiteral("--eject"), m_cue.path};
                startStage(Stage::Simulate, m_cdrdao, args, true,
                           QStringLiteral("Running the laser-off simulation…"));
            } else {
                startStage(Stage::Simulate, m_cdrecord, cdrecordArguments(true, true), true,
                           QStringLiteral("Running the laser-off simulation…"));
            }
            return;
        }
        startRealBurn();
    }

    QStringList cdrecordArguments(bool simulated, bool eject) const
    {
        QStringList args = {QStringLiteral("-v"),
                            m_useRaw96r ? QStringLiteral("-raw96r")
                                        : QStringLiteral("-dao"),
                            QStringLiteral("dev=%1").arg(m_device),
                            QStringLiteral("speed=%1").arg(m_stagedCue && m_useRaw96r ? qMin(m_speed, 4) : m_speed),
                            QStringLiteral("-swab")};
        if (m_cue.requiresShortTrack)
            args.append(QStringLiteral("-shorttrack"));
        if (simulated)
            args.append(QStringLiteral("-dummy"));
        if (eject)
            args.append(QStringLiteral("-eject"));
        args.append(QStringLiteral("cuefile=%1").arg(m_burnCuePath.isEmpty() ? m_cue.path : m_burnCuePath));
        return args;
    }

    bool stageBackendForElevation(const QString &program, QString *stagedProgram,
                                  QString *stagedLibraryPath, QString *error)
    {
        QString stagingBase = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
        if (stagingBase.isEmpty())
            stagingBase = QStringLiteral("/tmp");
        m_elevatedTemp = std::make_unique<QTemporaryDir>(
            QDir(stagingBase).filePath(QStringLiteral("pce-disc-burner-elevated-XXXXXX")));
        if (!m_elevatedTemp->isValid()) {
            *error = QStringLiteral("Could not create a temporary launch area for the burn tool.");
            return false;
        }

        const QFileDevice::Permissions directoryPermissions =
            QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
            QFileDevice::ReadGroup | QFileDevice::ExeGroup |
            QFileDevice::ReadOther | QFileDevice::ExeOther;
        if (!QFile::setPermissions(m_elevatedTemp->path(), directoryPermissions)) {
            *error = QStringLiteral("Could not make the temporary launch area accessible to "
                                    "the desktop authorization service.");
            return false;
        }

        const QString executableName = QFileInfo(program).fileName();
        *stagedProgram = QDir(m_elevatedTemp->path()).filePath(executableName);
        if (!QFile::copy(program, *stagedProgram)) {
            *error = QStringLiteral("Could not stage %1 outside the AppImage mount for elevated "
                                    "access.").arg(executableName);
            return false;
        }
        const QFileDevice::Permissions executablePermissions = directoryPermissions;
        if (!QFile::setPermissions(*stagedProgram, executablePermissions)) {
            *error = QStringLiteral("Could not make the staged %1 executable.").arg(executableName);
            return false;
        }

        const QString lddProgram = QStandardPaths::findExecutable(QStringLiteral("ldd"));
        if (lddProgram.isEmpty()) {
            *error = QStringLiteral("Could not inspect the burn tool's runtime libraries for "
                                    "the elevated AppImage launch.");
            return false;
        }
        QProcess dependencyProcess;
        dependencyProcess.start(lddProgram, {program});
        if (!dependencyProcess.waitForStarted() || !dependencyProcess.waitForFinished(10000) ||
            dependencyProcess.exitStatus() != QProcess::NormalExit ||
            dependencyProcess.exitCode() != 0) {
            *error = QStringLiteral("Could not inspect the burn tool's runtime libraries for "
                                    "the elevated launch.");
            return false;
        }

        const QString libraryDirectory = QDir(m_elevatedTemp->path()).filePath(QStringLiteral("lib"));
        if (!QDir().mkpath(libraryDirectory)) {
            *error = QStringLiteral("Could not create a temporary library directory for the "
                                    "elevated launch.");
            return false;
        }
        QFile::setPermissions(libraryDirectory, directoryPermissions);
        QStringList bundledLibraryDirs = qEnvironmentVariable("LD_LIBRARY_PATH").split(
            QLatin1Char(':'), Qt::SkipEmptyParts);
        for (QString &directory : bundledLibraryDirs)
            directory = QDir::cleanPath(directory);

        const QRegularExpression dependencyPattern(
            QStringLiteral(R"(^\s*\S+\s+=>\s+(\S+)\s+\()"));
        const QString dependencyOutput = QString::fromLocal8Bit(dependencyProcess.readAllStandardOutput()) +
                                         QString::fromLocal8Bit(dependencyProcess.readAllStandardError());
        const QStringList dependencyLines = dependencyOutput.split(QLatin1Char('\n'));
        for (const QString &line : dependencyLines) {
            const QRegularExpressionMatch match = dependencyPattern.match(line);
            if (!match.hasMatch())
                continue;
            const QString libraryPath = match.captured(1);
            const QString cleanLibraryPath = QDir::cleanPath(libraryPath);
            bool isBundled = false;
            for (const QString &directory : bundledLibraryDirs) {
                if (cleanLibraryPath.startsWith(directory + QLatin1Char('/'))) {
                    isBundled = true;
                    break;
                }
            }
            if (!isBundled)
                continue;

            const QFileInfo libraryInfo(libraryPath);
            if (!libraryInfo.isFile())
                continue;
            const QString stagedLibrary = QDir(libraryDirectory).filePath(libraryInfo.fileName());
            if (!QFileInfo::exists(stagedLibrary) && !QFile::copy(libraryPath, stagedLibrary)) {
                *error = QStringLiteral("Could not stage runtime library %1 for elevated access.")
                             .arg(libraryInfo.fileName());
                return false;
            }
            QFile::setPermissions(stagedLibrary,
                                  QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                      QFileDevice::ReadGroup | QFileDevice::ReadOther);
        }

        *stagedLibraryPath = libraryDirectory;
        return true;
    }

    void startRealBurn()
    {
        if (m_useRaw96r) {
            startMediaStatusCheck();
            return;
        }
        startRealBurnNow();
    }

    void startDriveReset()
    {
        startStage(Stage::ResetDrive, m_cdrecord,
                   {QStringLiteral("-reset"), QStringLiteral("dev=%1").arg(m_device)}, true,
                   QStringLiteral("Resetting the drive after the RAW96R dummy pass…"));
    }

    void startMediaStatusCheck()
    {
        m_mediaInfoOutput.clear();
        startStage(Stage::MediaCheck, m_cdrecord,
                   {QStringLiteral("-minfo"), QStringLiteral("dev=%1").arg(m_device)}, true,
                   QStringLiteral("Checking that the inserted disc is blank…"));
    }

    void startRealBurnNow()
    {
        if (m_useCdrdao) {
            QStringList args = {QStringLiteral("write"), QStringLiteral("--device"), m_device,
                                QStringLiteral("--driver"), m_driver,
                                QStringLiteral("--speed"), QString::number(m_speed),
                                QStringLiteral("--swap")};
            if (!postBurnChecks())
                args.append(QStringLiteral("--eject"));
            args.append(m_cue.path);
            startStage(Stage::Burn, m_cdrdao, args, true, QStringLiteral("Writing the disc…"));
        } else {
            startStage(Stage::Burn, m_cdrecord,
                       cdrecordArguments(false, !postBurnChecks()), true,
                       QStringLiteral("Writing the disc…"));
        }
    }

    void startStage(Stage stage, const QString &program, const QStringList &arguments,
                    bool elevated, const QString &status)
    {
        if (m_process.state() != QProcess::NotRunning) {
            finishJob(false, QStringLiteral("A previous process is still active."));
            return;
        }
        m_stage = stage;
        m_statusLabel->setText(status);
        m_progress->show();
        appendLog(QStringLiteral("$ %1 %2").arg(QFileInfo(program).fileName(), arguments.join(QLatin1Char(' '))));

        QString launchProgram = program;
        QStringList launchArguments = arguments;
        if (elevated && geteuid() != 0) {
            const QString pkexec = findBackend(QStringLiteral("pkexec"));
            const QString envProgram = QStandardPaths::findExecutable(QStringLiteral("env"));
            if (pkexec.isEmpty() || envProgram.isEmpty()) {
                finishJob(false,
                          QStringLiteral("Optical-drive access needs PolicyKit (pkexec), but it "
                                         "is unavailable. Install a desktop PolicyKit agent or "
                                         "configure permissions for the optical drive."));
                return;
            }

            QString stagingError;
            QString stagedProgram;
            QString stagedLibraryPath;
            if (!stageBackendForElevation(program, &stagedProgram, &stagedLibraryPath,
                                          &stagingError)) {
                finishJob(false, stagingError);
                return;
            }

            // pkexec deliberately clears LD_LIBRARY_PATH. Run env as the
            // authenticated command and point it at copies of AppImage-only
            // libraries, since elevated processes cannot access FUSE mounts
            // owned by the graphical user session.
            launchProgram = pkexec;
            // pkexec also starts the command in /, so relative FILE entries
            // in the CUE sheet would not resolve; change into its directory.
            launchArguments = {envProgram,
                               QStringLiteral("--chdir=%1")
                                   .arg(QFileInfo(m_cue.path).absolutePath()),
                               QStringLiteral("LD_LIBRARY_PATH=%1").arg(stagedLibraryPath),
                               stagedProgram};
            launchArguments.append(arguments);
            appendLog(QStringLiteral("Requesting optical-drive access through the desktop "
                                     "authentication dialog…"));
        }
        m_process.setWorkingDirectory(QFileInfo(m_cue.path).absolutePath());
        m_process.start(launchProgram, launchArguments);
    }

    void processFinished(int exitCode, QProcess::ExitStatus exitStatus)
    {
        appendProcessOutput(m_process.readAllStandardOutput());
        appendProcessOutput(m_process.readAllStandardError());
        m_elevatedTemp.reset();
        const Stage completedStage = m_stage;
        m_stage = Stage::None;
        if (exitStatus != QProcess::NormalExit || exitCode != 0) {
            if (exitCode == 126) {
                finishJob(false, QStringLiteral("Desktop authorization was canceled or denied."));
                return;
            }
            if ((completedStage == Stage::Simulate || completedStage == Stage::Burn) &&
                !m_useRaw96r && cdrecordRejectedDaoCueSheet()) {
                m_useRaw96r = true;
                appendLog(QStringLiteral("cdrecord rejected the SAO CUE sheet before writing "
                                         "the lead-in; retrying in RAW96R mode as recommended."));
                if (completedStage == Stage::Simulate) {
                    const auto answer = QMessageBox::warning(
                        this, QStringLiteral("RAW96R simulation required"),
                        QStringLiteral("cdrecord recommends retrying this layout in RAW96R mode. "
                                       "Most CD writers do not support dummy writes in raw mode, "
                                       "and the pass may mark the medium complete. Continue only "
                                       "with sacrificial rewritable media."),
                        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
                    if (answer != QMessageBox::Yes) {
                        finishJob(false, QStringLiteral("RAW96R simulation canceled; no real write "
                                                        "was started."));
                        return;
                    }
                    startStage(Stage::Simulate, m_cdrecord, cdrecordArguments(true, true), true,
                               QStringLiteral("Retrying the simulation in RAW96R mode…"));
                } else {
                    startMediaStatusCheck();
                }
                return;
            }
            if (completedStage == Stage::ShowToc && !m_cdrecord.isEmpty()) {
                appendLog(QStringLiteral("Cdrdao rejected this CUE layout; retrying with cdrecord."));
                m_useCdrdao = false;
                m_driverOptionActive = false;
                m_driverCombo->setEnabled(false);
                if (!prepareCdrecordCue())
                    return;
                startSimulationOrBurn();
                return;
            }
            if (completedStage == Stage::Burn && m_useRaw96r &&
                m_log->toPlainText().contains(QStringLiteral("Cannot get next writable address"),
                                              Qt::CaseInsensitive)) {
                finishJob(false,
                          QStringLiteral("The drive reports this disc as complete or not writable, "
                                         "and the real write failed before its lead-in. It may be "
                                         "stale RAW dummy status or previously recorded media. "
                                         "Power-cycle the drive, then retry with a fresh blank "
                                         "CD-R. A recorded CD-R cannot be erased."));
                return;
            }
            if (completedStage == Stage::ResetDrive) {
                // A drive reset is only best-effort cleanup after a RAW96R dummy pass.
                // Many SATA optical drives reject SG_SCSI_RESET; the disc can still be
                // replaced and the real burn can proceed without it.
                if (m_rawSimulationResetPending) {
                    appendLog(QStringLiteral("The drive refused the reset command. This is common "
                                             "on SATA optical drives and does not prevent burning; "
                                             "the dummy disc must still be replaced."));
                    m_rawSimulationResetPending = false;
                    const auto answer = QMessageBox::question(
                        this, QStringLiteral("RAW96R dummy run completed"),
                        QStringLiteral("The drive refused its reset command, but the dummy pass is "
                                       "over. Eject the dummy disc and insert a fresh blank CD-R. "
                                       "Continue after the fresh blank disc is inserted?"),
                        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
                    if (answer == QMessageBox::Yes)
                        startMediaStatusCheck();
                    else
                        finishJob(true, QStringLiteral("Dummy run finished; no real write was started."));
                    return;
                }
                finishJob(false,
                          QStringLiteral("cdrecord could not reset the optical drive. If the drive "
                                         "still answers -minfo, the reset is not needed: eject the "
                                         "disc and insert a fresh blank CD-R. Power-cycle the drive "
                                         "only if it has stopped responding."));
                return;
            }
            if (completedStage == Stage::MediaCheck) {
                finishJob(false,
                          QStringLiteral("Could not read the disc status, so the real write was "
                                         "not started. Eject and reinsert a fresh blank CD-R, or "
                                         "power-cycle the drive if it still reports stale status."));
                return;
            }
            if (completedStage == Stage::TocCheck || completedStage == Stage::Eject) {
                finishJob(completedStage == Stage::Eject ? m_ejectResult : false,
                          completedStage == Stage::Eject
                              ? m_ejectMessage + QStringLiteral(" (the drive could not eject the disc)")
                              : QStringLiteral("Burn completed, but the disc's TOC could not be read back."));
                return;
            }
            const QString action = completedStage == Stage::Verify
                                       ? QStringLiteral("Disc readback verification")
                                       : QStringLiteral("Burning operation");
            finishJob(false, QStringLiteral("%1 failed with exit code %2.").arg(action).arg(exitCode));
            return;
        }

        switch (completedStage) {
        case Stage::ShowToc:
            startStage(Stage::ReadTest, m_cdrdao, {QStringLiteral("read-test"), m_cue.path}, false,
                       QStringLiteral("Checking the image files…"));
            break;
        case Stage::ReadTest:
            startSimulationOrBurn();
            break;
        case Stage::Simulate: {
            if (m_cue.requiresShortTrack &&
                m_log->toPlainText().contains(QStringLiteral("pad data"), Qt::CaseInsensitive)) {
                finishJob(false,
                          QStringLiteral("The dummy run completed, but cdrecord padded a short "
                                         "track. The CUE positions would shift, so the real write "
                                         "was stopped."));
                break;
            }
            if (m_useRaw96r) {
                appendLog(QStringLiteral("RAW96R dummy run completed; this does not prove the "
                                         "drive kept the medium laser-off."));
                m_rawSimulationResetPending = true;
                startDriveReset();
                break;
            }
            appendLog(QStringLiteral("Simulation passed."));
            const auto answer = QMessageBox::question(
                this, QStringLiteral("Simulation passed"),
                QStringLiteral("The simulated run completed. Reinsert the same blank CD-R, "
                               "then continue with the real burn?"),
                QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
            if (answer == QMessageBox::Yes)
                startRealBurn();
            else
                finishJob(true, QStringLiteral("Simulation finished; no disc was written."));
            break;
        }
        case Stage::ResetDrive: {
            appendLog(QStringLiteral("Drive reset command completed."));
            if (!m_rawSimulationResetPending) {
                startMediaStatusCheck();
                break;
            }
            m_rawSimulationResetPending = false;
            const auto answer = QMessageBox::question(
                this, QStringLiteral("RAW96R dummy run completed"),
                QStringLiteral("RAW96R dummy mode is not supported by many CD writers and may "
                               "leave the drive or medium marked complete. The drive reset was "
                               "sent. Insert a fresh blank CD-R now; do not reuse the simulation "
                               "disc. Continue after the blank disc is inserted?"),
                QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
            if (answer == QMessageBox::Yes)
                startMediaStatusCheck();
            else
                finishJob(true, QStringLiteral("Dummy run finished; no real write was started."));
            break;
        }
        case Stage::MediaCheck: {
            QString diskStatus;
            const QStringList lines = m_mediaInfoOutput.split(QLatin1Char('\n'));
            for (const QString &line : lines) {
                const QString trimmed = line.trimmed();
                const QString prefix = QStringLiteral("disk status:");
                if (trimmed.startsWith(prefix, Qt::CaseInsensitive)) {
                    diskStatus = trimmed.mid(prefix.size()).trimmed();
                    break;
                }
            }
            if (diskStatus.compare(QStringLiteral("empty"), Qt::CaseInsensitive) != 0) {
                const QString status = diskStatus.isEmpty()
                                           ? QStringLiteral("unknown")
                                           : diskStatus;
                if (status.compare(QStringLiteral("complete"), Qt::CaseInsensitive) == 0 ||
                    status.compare(QStringLiteral("incomplete/appendable"),
                                   Qt::CaseInsensitive) == 0) {
                    finishJob(false,
                              QStringLiteral("The disc in the drive is already recorded (status "
                                             "'%1'), and a CD-R cannot be erased or reset. Eject "
                                             "it, insert a fresh blank CD-R, then press Burn again. "
                                             "If a blank disc is already inserted, eject and "
                                             "reinsert it, or power-cycle the drive so it "
                                             "re-reads the media.")
                                  .arg(status));
                    break;
                }
                finishJob(false,
                          QStringLiteral("The drive reports disc status '%1', not empty. The "
                                         "real write was stopped before OPC or lead-in. Insert a "
                                         "fresh blank CD-R, then press Burn again.")
                              .arg(status));
                break;
            }
            appendLog(QStringLiteral("Blank-disc preflight passed: disk status is empty."));
            startRealBurnNow();
            break;
        }
        case Stage::Burn:
            appendLog(QStringLiteral("Write operation completed successfully."));
            if (m_tocCheck->isChecked())
                startTocCheck();
            else if (m_verifyCheck->isChecked())
                startReadbackVerification();
            else
                finishJob(true, QStringLiteral("Burn completed successfully."));
            break;
        case Stage::TocCheck: {
            QString report;
            const bool match = checkWrittenToc(m_cue, m_tocOutput, &report);
            appendLog(QStringLiteral("Disc TOC compared with the CUE:\n%1").arg(report));
            if (!match) {
                startEject(false, QStringLiteral(
                    "The burned disc's track layout does NOT match the CUE (see the table above). "
                    "A PC-FX will not boot this disc: do not use it."));
                break;
            }
            appendLog(QStringLiteral("TOC check passed: every track starts where the CUE says."));
            if (m_verifyCheck->isChecked())
                startReadbackVerification();
            else
                startEject(true, QStringLiteral("Burn completed and the disc layout matches the CUE."));
            break;
        }
        case Stage::Eject:
            finishJob(m_ejectResult, m_ejectMessage);
            break;
        case Stage::Verify: {
            QString comparison;
            const bool match = compareDiscReadback(m_cue, m_verifyPath, &comparison);
            appendLog(comparison);
            if (m_verifyTemp)
                m_verifyTemp.reset();
            startEject(match, match ? QStringLiteral("Burn and disc readback verification completed.")
                                    : QStringLiteral("Burn completed, but disc verification failed."));
            break;
        }
        case Stage::None:
            break;
        }
    }

    void startTocCheck()
    {
        m_tocOutput.clear();
        startStage(Stage::TocCheck, m_cdrecord,
                   {QStringLiteral("-toc"), QStringLiteral("dev=%1").arg(m_device)}, true,
                   QStringLiteral("Reading the burned disc's TOC…"));
    }

    void startEject(bool result, const QString &message)
    {
        m_ejectResult = result;
        m_ejectMessage = message;
        if (m_cdrecord.isEmpty()) {
            finishJob(result, message);
            return;
        }
        startStage(Stage::Eject, m_cdrecord,
                   {QStringLiteral("-eject"), QStringLiteral("dev=%1").arg(m_device)}, true,
                   QStringLiteral("Ejecting the disc…"));
    }

    void startReadbackVerification()
    {
        if (m_cdrdao.isEmpty()) {
            finishJob(false, QStringLiteral("Burn completed, but cdrdao is unavailable for raw readback."));
            return;
        }
        m_verifyTemp = std::make_unique<QTemporaryDir>(
            QDir::temp().filePath(QStringLiteral("pce-disc-burn-verify-XXXXXX")));
        if (!m_verifyTemp->isValid()) {
            finishJob(false, QStringLiteral("Burn completed, but a temporary readback file could not be created."));
            return;
        }
        QFile::setPermissions(m_verifyTemp->path(),
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
                                  QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                                  QFileDevice::ReadOther | QFileDevice::ExeOther);
        m_verifyPath = QDir(m_verifyTemp->path()).filePath(QStringLiteral("readback.raw"));
        // readcd cannot return raw 2352-byte sectors (only 2048-byte cooked data or a
        // 2448-byte clone); cdrdao read-cd --read-raw can, which is what a sector
        // comparison against a MODE1/2352 or MODE2/2352 image needs.
        const QStringList args = {QStringLiteral("read-cd"), QStringLiteral("--device"), m_device,
                                  QStringLiteral("--driver"), QStringLiteral("generic-mmc-raw"),
                                  QStringLiteral("--read-raw"), QStringLiteral("--datafile"), m_verifyPath,
                                  QDir(m_verifyTemp->path()).filePath(QStringLiteral("readback.toc"))};
        startStage(Stage::Verify, m_cdrdao, args, true,
                   QStringLiteral("Reading the disc back (raw sectors) for verification…"));
    }

    void appendProcessOutput(const QByteArray &bytes)
    {
        if (bytes.isEmpty())
            return;
        QString output = QString::fromLocal8Bit(bytes);
        output.remove(QLatin1Char('\b'));
        output.replace(QLatin1Char('\r'), QLatin1Char('\n'));
        const QStringList lines = output.split(QLatin1Char('\n'));
        for (const QString &line : lines) {
            const QString trimmed = line.trimmed();
            if (!trimmed.isEmpty()) {
                if (m_stage == Stage::MediaCheck)
                    m_mediaInfoOutput += trimmed + QLatin1Char('\n');
                if (m_stage == Stage::TocCheck)
                    m_tocOutput += trimmed + QLatin1Char('\n');
                appendLog(trimmed);
            }
        }
    }

    bool cdrecordRejectedDaoCueSheet() const
    {
        const QString output = m_log->toPlainText();
        return output.contains(QStringLiteral("CUE sheet still not accepted"),
                               Qt::CaseInsensitive) &&
               output.contains(QStringLiteral("Could not write Lead-in"),
                               Qt::CaseInsensitive);
    }

    void appendLog(const QString &line)
    {
        m_log->appendPlainText(line);
        QScrollBar *bar = m_log->verticalScrollBar();
        bar->setValue(bar->maximum());
    }

    void finishJob(bool success, const QString &message)
    {
        m_elevatedTemp.reset();
        m_busy = false;
        m_stage = Stage::None;
        m_progress->hide();
        m_statusLabel->setText(message);
        appendLog(message);
        updateBurnButton();
        if (success)
            QMessageBox::information(this, QStringLiteral("PC Engine / PC-FX Disc Burner"), message);
        else
            QMessageBox::warning(this, QStringLiteral("PC Engine / PC-FX Disc Burner"), message);
    }

    QPushButton *m_selectButton = nullptr;
    QFrame *m_dropCard = nullptr;
    QLabel *m_selectedFile = nullptr;
    QComboBox *m_driveCombo = nullptr;
    QLabel *m_driveMessage = nullptr;
    QComboBox *m_speedCombo = nullptr;
    QComboBox *m_driverCombo = nullptr;
    QCheckBox *m_simulateCheck = nullptr;
    QCheckBox *m_verifyCheck = nullptr;
    QCheckBox *m_tocCheck = nullptr;
    QPushButton *m_burnButton = nullptr;
    QLabel *m_statusLabel = nullptr;
    QProgressBar *m_progress = nullptr;
    QPlainTextEdit *m_log = nullptr;

    QProcess m_process;
    std::unique_ptr<QTemporaryDir> m_verifyTemp;
    std::unique_ptr<QTemporaryDir> m_elevatedTemp;
    CueInfo m_cue;
    QString m_cuePath;
    QString m_device;
    QString m_cdrdao;
    QString m_cdrecord;
    QString m_readcd;
    QString m_verifyPath;
    QString m_mediaInfoOutput;
    QString m_tocOutput;
    QString m_burnCuePath;   // CUE handed to cdrecord (rewritten if needed)
    std::unique_ptr<QTemporaryDir> m_stagedCue;
    QString m_driver;
    int m_speed = 16;
    Stage m_stage = Stage::None;
    bool m_busy = false;
    bool m_useCdrdao = false;
    bool m_driverOptionActive = false;
    bool m_rawSimulationResetPending = false;
    bool m_useRaw96r = false;
    bool m_ejectResult = false;
    QString m_ejectMessage;
};

// Headless layout check, used by tests and for diagnosing a CUE without a drive:
//   pce-disc-burner --check-cue image.cue [--stage DIR]
static int checkCueCommand(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const CueInfo cue = readCue(QString::fromLocal8Bit(argv[2]));
    if (!cue.error.isEmpty()) {
        printf("ERROR %s\n", qPrintable(cue.error));
        return 2;
    }
    printf("TOC");
    for (const TrackLayout &t : cue.layout.tracks)
        printf(" %lld", static_cast<long long>(t.start));
    printf(" %lld\n", static_cast<long long>(cue.layout.leadOut));
    for (qsizetype i = 0; i < cue.tracks.size(); ++i) {
        const TrackLayout &t = cue.layout.tracks.at(i);
        printf("track %d %s start=%lld pregap=%lld end=%lld\n", int(i + 1),
               qPrintable(cue.tracks.at(i).modeName), static_cast<long long>(t.start),
               static_cast<long long>(t.start - t.pregapStart), static_cast<long long>(t.end));
    }
    printf("in_file_pregap %s\n", cue.layout.hasInFilePregap ? "yes" : "no");
    printf("disc_id %s\n", cue.discId < 0 ? "unspecified" : qPrintable(QString::number(cue.discId, 16)));
    if (argc >= 5 && QString::fromLocal8Bit(argv[3]) == QStringLiteral("--readback")) {
        QString details;
        const bool ok = compareDiscReadback(cue, QString::fromLocal8Bit(argv[4]), &details);
        printf("%s %s\n", ok ? "READBACK_OK" : "READBACK_FAIL", qPrintable(details));
        return ok ? 0 : 3;
    }
    if (argc >= 5 && QString::fromLocal8Bit(argv[3]) == QStringLiteral("--stage")) {
        QString staged, error;
        QDir().mkpath(QString::fromLocal8Bit(argv[4]));
        if (!writeCdrecordCue(cue, QString::fromLocal8Bit(argv[4]), &staged, &error)) {
            printf("ERROR %s\n", qPrintable(error));
            return 2;
        }
        printf("staged %s\n", qPrintable(staged));
    }
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc >= 3 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--check-cue"))
        return checkCueCommand(argc, argv);
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("PC Engine / PC-FX Disc Burner"));
    QApplication::setOrganizationName(QStringLiteral("Homebrew Tools"));
    BurnerWindow window;
    window.show();
    return app.exec();
}
