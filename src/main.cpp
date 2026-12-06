#include <QApplication>
#include <QBuffer>
#include <QDataStream>
#include <QTemporaryFile>
#include <QByteArray>
#include <QColor>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCursor>
#include <QDateTime>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDBusUnixFileDescriptor>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QKeyEvent>
#include <QList>
#include <QLockFile>
#include <QMouseEvent>
#include <QPainter>
#include <QPalette>
#include <QProcess>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QCheckBox>
#include <QSpinBox>
#include <QPushButton>
#include <QLabel>
#include <QMessageBox>
#include <QColorDialog>
#include <QComboBox>
#include <QSystemTrayIcon>
#include <QMenu>
#include <QStyle>
#include <QSizePolicy>
#include <QTimer>
#include <QDesktopServices>
#include <QUrl>
#include <QAction>
#include <QTabWidget>
#include <QSlider>
#include <QListWidget>
#include <QClipboard>
#include <QFileIconProvider>
#include <QGroupBox>
#include <QDirIterator>
#include <QImageReader>
#include <QPixmap>
#include <QImageWriter>
#include <QStorageInfo>
#include <QUuid>
#include <QCryptographicHash>
#include <QScrollArea>
#include <algorithm>
#include <QSaveFile>
#include <QScreen>
#include <QStandardPaths>
#include <QThread>
#include <QVariantMap>
#include <QWidget>
#include <QWindow>

#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>

enum class Target {
    Region,
    ActiveWindow,
    Fullscreen,
    Workspace,
};

enum class Output {
    Clipboard,
    File,
    Stdout,
    Autosave,
    SaveDialog,
};

enum class SelectionAction {
    None,
    Clipboard,
    Save,
};

struct Config {
    Target target = Target::Region;
    Output output = Output::Clipboard;
    QString filePath;
    QString autosaveDir;
    QString autosaveTemplate = QStringLiteral("{app}_{random}");
    QString folderTemplate = QStringLiteral("yyyy-MM");
    QString appName = QStringLiteral("unknown");
    int randomLength = 10;
    QString screenName;
    bool cursorMonitor = false;
    bool copyToClipboard = false;
    bool captureSound = true;
    int soundVolume = 50;
    QString soundStyle = QStringLiteral("soft");
    QString soundFile;
    bool notifications = true;
    QString secondaryDir;
    QString secondaryMount;
    QString imageFormat = QStringLiteral("png");
    int imageQuality = 90;
    int pngCompression = 6;
    bool retryCopies = true;
    bool ocr = false;
    QString ocrLanguage = QStringLiteral("eng");
    bool printPath = false;
    bool includeCursor = false;
    bool includeDecoration = false;
    bool nativeResolution = false;
    bool interactive = false;
    bool freeze = true;
    bool debug = false;
    bool chooseOutput = true;
    int delayMs = 40;
    QColor borderColor;
};

struct FrozenScreen {
    QRect geometry;
    QImage image;
};

struct Selection {
    QRect globalRect;
    QList<FrozenScreen> frozenScreens;
    SelectionAction action = SelectionAction::None;
};

class SelectorWindow;

struct ActionButton {
    QRect rect;
    QString label;
    QString iconName;
    SelectionAction action = SelectionAction::None;
};

struct SelectionState {
    QPoint startGlobal;
    QPoint currentGlobal;
    QList<SelectorWindow *> windows;
    bool chooseOutput = true;
    bool selecting = false;
    bool awaitingAction = false;
    bool accepted = false;
    SelectionAction action = SelectionAction::None;
};

static QRect normalizedSelectionRect(const QPoint &start, const QPoint &current)
{
    return QRect(start, current).normalized();
}

static bool readExact(int fd, uchar *data, qsizetype size)
{
    qsizetype offset = 0;

    while (offset < size) {
        const ssize_t n = read(fd, data + offset, size - offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        offset += n;
    }

    return true;
}

static QImage imageFromKWinResult(const QVariantMap &results, int readFd, bool debug, const char *context)
{
    const QString type = results.value(QStringLiteral("type")).toString();
    if (type != QStringLiteral("raw")) {
        std::fprintf(stderr, "kwinshot: unsupported screenshot result type: %s\n", qPrintable(type));
        return {};
    }

    for (const QString &key : {QStringLiteral("width"),
                               QStringLiteral("height"),
                               QStringLiteral("stride"),
                               QStringLiteral("format")}) {
        if (!results.contains(key)) {
            std::fprintf(stderr, "kwinshot: missing screenshot metadata: %s\n", qPrintable(key));
            return {};
        }
    }

    const int width = results.value(QStringLiteral("width")).toUInt();
    const int height = results.value(QStringLiteral("height")).toUInt();
    const int stride = results.value(QStringLiteral("stride")).toUInt();
    const auto format = static_cast<QImage::Format>(results.value(QStringLiteral("format")).toUInt());

    if (debug) {
        std::fprintf(stderr, "kwinshot: %s result type=%s width=%d height=%d stride=%d format=%d\n",
                     context,
                     qPrintable(type),
                     width,
                     height,
                     stride,
                     int(format));
    }

    if (width <= 0 || height <= 0 || stride <= 0) {
        std::fprintf(stderr, "kwinshot: invalid image metadata\n");
        return {};
    }

    QImage image(width, height, format);
    if (image.isNull()) {
        std::fprintf(stderr, "kwinshot: failed to allocate screenshot image\n");
        return {};
    }

    const qsizetype sourceStride = stride;
    const qsizetype targetStride = image.bytesPerLine();
    if (sourceStride == targetStride) {
        if (!readExact(readFd, image.bits(), targetStride * height)) {
            std::fprintf(stderr, "kwinshot: failed to read screenshot bytes\n");
            return {};
        }
        return image;
    }

    if (debug) {
        std::fprintf(stderr,
                     "kwinshot: stride mismatch source=%lld target=%lld, reading row by row\n",
                     static_cast<long long>(sourceStride),
                     static_cast<long long>(targetStride));
    }

    QByteArray row;
    row.resize(sourceStride);
    const qsizetype copyBytes = qMin(sourceStride, targetStride);
    for (int y = 0; y < height; ++y) {
        if (!readExact(readFd, reinterpret_cast<uchar *>(row.data()), sourceStride)) {
            std::fprintf(stderr, "kwinshot: failed to read screenshot bytes\n");
            return {};
        }

        uchar *targetRow = image.scanLine(y);
        std::memcpy(targetRow, row.constData(), size_t(copyBytes));
        if (copyBytes < targetStride) {
            std::memset(targetRow + copyBytes, 0, size_t(targetStride - copyBytes));
        }
    }

    return image;
}

static QDBusInterface screenshotInterface()
{
    return QDBusInterface(
        QStringLiteral("org.kde.KWin"),
        QStringLiteral("/org/kde/KWin/ScreenShot2"),
        QStringLiteral("org.kde.KWin.ScreenShot2"),
        QDBusConnection::sessionBus());
}

template <typename Call>
static QImage captureWithPipe(Call call, bool debug, const char *context)
{
    int pipeFds[2];
    if (pipe(pipeFds) != 0) {
        std::perror("kwinshot: pipe");
        return {};
    }

    QDBusReply<QVariantMap> reply = call(pipeFds[1]);
    close(pipeFds[1]);

    if (!reply.isValid()) {
        close(pipeFds[0]);
        std::fprintf(stderr, "kwinshot: %s: %s\n",
                     qPrintable(reply.error().name()),
                     qPrintable(reply.error().message()));
        return {};
    }

    QImage image = imageFromKWinResult(reply.value(), pipeFds[0], debug, context);
    close(pipeFds[0]);
    return image;
}

static QVariantMap captureOptions(bool includeCursor, bool includeDecoration = false, bool nativeResolution = false)
{
    QVariantMap options;
    options.insert(QStringLiteral("include-cursor"), includeCursor);
    options.insert(QStringLiteral("include-decoration"), includeDecoration);
    options.insert(QStringLiteral("native-resolution"), nativeResolution);
    return options;
}

static QImage captureArea(const QRect &region, bool includeCursor, bool debug)
{
    QDBusInterface iface = screenshotInterface();
    const QVariantMap options = captureOptions(includeCursor);

    return captureWithPipe([&](int writeFd) {
        return QDBusReply<QVariantMap>(iface.call(
            QStringLiteral("CaptureArea"),
            region.x(),
            region.y(),
            uint(region.width()),
            uint(region.height()),
            options,
            QVariant::fromValue(QDBusUnixFileDescriptor(writeFd))));
    }, debug, "area");
}

static QImage captureActiveWindow(bool includeCursor, bool includeDecoration, bool nativeResolution, bool debug)
{
    QDBusInterface iface = screenshotInterface();
    const QVariantMap options = captureOptions(includeCursor, includeDecoration, nativeResolution);

    return captureWithPipe([&](int writeFd) {
        return QDBusReply<QVariantMap>(iface.call(
            QStringLiteral("CaptureActiveWindow"),
            options,
            QVariant::fromValue(QDBusUnixFileDescriptor(writeFd))));
    }, debug, "active-window");
}

static QImage captureScreen(const QString &name, bool includeCursor, bool nativeResolution, bool debug)
{
    QDBusInterface iface = screenshotInterface();
    const QVariantMap options = captureOptions(includeCursor, false, nativeResolution);

    return captureWithPipe([&](int writeFd) {
        return QDBusReply<QVariantMap>(iface.call(
            QStringLiteral("CaptureScreen"),
            name,
            options,
            QVariant::fromValue(QDBusUnixFileDescriptor(writeFd))));
    }, debug, "screen");
}

static QImage captureActiveScreen(bool includeCursor, bool nativeResolution, bool debug)
{
    QDBusInterface iface = screenshotInterface();
    const QVariantMap options = captureOptions(includeCursor, false, nativeResolution);

    return captureWithPipe([&](int writeFd) {
        return QDBusReply<QVariantMap>(iface.call(
            QStringLiteral("CaptureActiveScreen"),
            options,
            QVariant::fromValue(QDBusUnixFileDescriptor(writeFd))));
    }, debug, "active-screen");
}

static QImage captureWorkspace(bool includeCursor, bool nativeResolution, bool debug)
{
    QDBusInterface iface = screenshotInterface();
    const QVariantMap options = captureOptions(includeCursor, false, nativeResolution);

    return captureWithPipe([&](int writeFd) {
        return QDBusReply<QVariantMap>(iface.call(
            QStringLiteral("CaptureWorkspace"),
            options,
            QVariant::fromValue(QDBusUnixFileDescriptor(writeFd))));
    }, debug, "workspace");
}

static QImage captureInteractive(uint kind, bool includeCursor, bool includeDecoration, bool nativeResolution, bool debug)
{
    QDBusInterface iface = screenshotInterface();
    const QVariantMap options = captureOptions(includeCursor, includeDecoration, nativeResolution);

    return captureWithPipe([&](int writeFd) {
        return QDBusReply<QVariantMap>(iface.call(
            QStringLiteral("CaptureInteractive"),
            kind,
            options,
            QVariant::fromValue(QDBusUnixFileDescriptor(writeFd))));
    }, debug, "interactive");
}

static QByteArray imageToPng(const QImage &image)
{
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);

    if (!image.save(&buffer, "PNG")) {
        std::fprintf(stderr, "kwinshot: failed to encode PNG\n");
        return {};
    }

    return png;
}

static QString targetName(Target target)
{
    switch (target) {
    case Target::Region:
        return QStringLiteral("region");
    case Target::ActiveWindow:
        return QStringLiteral("active-window");
    case Target::Fullscreen:
        return QStringLiteral("fullscreen");
    case Target::Workspace:
        return QStringLiteral("workspace");
    }

    return QStringLiteral("screenshot");
}

static QString expandHomePath(const QString &path)
{
    if (path == QStringLiteral("~")) {
        return QDir::homePath();
    }

    if (path.startsWith(QStringLiteral("~/"))) {
        return QDir::homePath() + path.sliced(1);
    }

    return path;
}

static QString autosavePath(const Config &config);

static void stopProcess(QProcess &process)
{
    if (process.state() == QProcess::NotRunning) {
        return;
    }

    process.terminate();
    if (!process.waitForFinished(1000)) {
        process.kill();
        process.waitForFinished(1000);
    }
}

static bool writeClipboard(const QByteArray &png, const QString &mime = QStringLiteral("image/png"))
{
    QProcess wlCopy;
    wlCopy.start(QStringLiteral("wl-copy"), {QStringLiteral("--type"), mime});

    if (!wlCopy.waitForStarted(2000)) {
        std::fprintf(stderr, "kwinshot: failed to start wl-copy\n");
        return false;
    }

    qsizetype offset = 0;
    while (offset < png.size()) {
        const qint64 written = wlCopy.write(png.constData() + offset, png.size() - offset);
        if (written < 0) {
            std::fprintf(stderr, "kwinshot: failed to write to wl-copy: %s\n", qPrintable(wlCopy.errorString()));
            stopProcess(wlCopy);
            return false;
        }
        if (written == 0) {
            if (!wlCopy.waitForBytesWritten(10000)) {
                std::fprintf(stderr, "kwinshot: timed out writing to wl-copy: %s\n", qPrintable(wlCopy.errorString()));
                stopProcess(wlCopy);
                return false;
            }
            continue;
        }
        offset += written;
    }

    wlCopy.closeWriteChannel();

    if (!wlCopy.waitForFinished(10000)) {
        std::fprintf(stderr, "kwinshot: timed out waiting for wl-copy\n");
        stopProcess(wlCopy);
        return false;
    }

    if (wlCopy.exitStatus() != QProcess::NormalExit || wlCopy.exitCode() != 0) {
        const QString error = QString::fromLocal8Bit(wlCopy.readAllStandardError()).trimmed();
        if (error.isEmpty()) {
            std::fprintf(stderr, "kwinshot: wl-copy failed\n");
        } else {
            std::fprintf(stderr, "kwinshot: wl-copy failed: %s\n", qPrintable(error));
        }
        return false;
    }

    return true;
}

// An original, quiet 110 ms confirmation tone. No downloaded sound files
// or extra Qt modules are required; playback uses the desktop audio server.
static bool playAudioFile(const QString &path, int volume, QString *error)
{
    QStringList errors;
    for (const QString &name : {QStringLiteral("pw-play"), QStringLiteral("paplay")}) {
        const QString player = QStandardPaths::findExecutable(name);
        if (player.isEmpty()) continue;
        QProcess process;
        QStringList args;
        if (name == QStringLiteral("pw-play"))
            args << QStringLiteral("--volume=") + QString::number(volume / 100.0, 'f', 3);
        else
            args << QStringLiteral("--volume=") + QString::number(volume * 65536 / 100);
        args << path;
        process.start(player, args);
        if (process.waitForStarted(1000) && process.waitForFinished(5000) &&
            process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0)
            return true;
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished(500);
        }
        errors << name + QStringLiteral(": ") + QString::fromUtf8(process.readAllStandardError()).trimmed()
            + QStringLiteral(" ") + process.errorString();
    }
    const QString message = errors.isEmpty() ? QStringLiteral("Install pw-play or paplay.") : errors.join(QStringLiteral("\n"));
    if (error) *error = message;
    std::fprintf(stderr, "kwinshot: audio playback failed: %s\n", qPrintable(message));
    return false;
}

static bool playCaptureSound(int volume = 50, const QString &style = QStringLiteral("soft"),
                             const QString &custom = {}, QString *error = nullptr)
{
    volume = qBound(0, volume, 100);
    if (volume == 0) return true;
    if (style == QStringLiteral("custom")) {
        const QString path = QFileInfo(custom).absoluteFilePath();
        if (!QFileInfo(path).isFile()) {
            if (error) *error = QStringLiteral("Choose an existing WAV file.");
            return false;
        }
        return playAudioFile(path, volume, error);
    }

    constexpr int rate = 24000;
    constexpr double pi = 3.14159265358979323846;
    const bool shutter = style == QStringLiteral("shutter");
    const bool chime = style == QStringLiteral("chime");
    const double duration = shutter ? 0.095 : chime ? 0.24 : 0.11;
    const int samples = int(rate * duration);
    QByteArray wav;
    QDataStream out(&wav, QIODevice::WriteOnly);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32(36 + samples * 2);
    out.writeRawData("WAVEfmt ", 8);
    out << quint32(16) << quint16(1) << quint16(1) << quint32(rate)
        << quint32(rate * 2) << quint16(2) << quint16(16);
    out.writeRawData("data", 4);
    out << quint32(samples * 2);
    quint32 noise = 1234567;
    for (int i = 0; i < samples; ++i) {
        const double t = double(i) / rate;
        double sample;
        if (shutter) {
            noise = noise * 1664525u + 1013904223u;
            const double n = (double(noise >> 16) / 32767.5) - 1.0;
            const double envelope = std::exp(-t * 95) + (t >= 0.035 ? 0.65 * std::exp(-(t - 0.035) * 110) : 0.0);
            sample = 0.7 * n * envelope + 0.3 * std::sin(2 * pi * 420 * t) * envelope;
        } else if (chime) {
            const double offset = t >= 0.09 ? t - 0.09 : t;
            const double freq = t >= 0.09 ? 1568.0 : 1046.5;
            sample = std::sin(2 * pi * freq * offset) * qMin(1.0, offset / 0.004) * std::exp(-offset * 17);
        } else {
            sample = (0.72 * std::sin(2 * pi * 950 * t) + 0.28 * std::sin(2 * pi * 1450 * t))
                * qMin(1.0, t / 0.004) * std::exp(-t * 35);
        }
        sample *= qBound(0.0, (duration - t) / 0.008, 1.0);
        // Apply built-in gain in the samples, independent of server stream-volume policy.
        const double gain = std::pow(volume / 100.0, 1.5);
        out << qint16(qBound(-32767.0, 14000.0 * gain * sample, 32767.0));
    }
    QTemporaryFile file(QDir::temp().filePath(QStringLiteral("kwinshot-sound-XXXXXX.wav")));
    if (!file.open() || file.write(wav) != wav.size() || !file.flush()) {
        if (error) *error = QStringLiteral("Could not create temporary audio file.");
        return false;
    }
    file.close();
    return playAudioFile(file.fileName(), 100, error);
}

static QString localScreenshotDir()
{
    QString path = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (path.isEmpty()) path = QDir::homePath() + QStringLiteral("/Pictures");
    return QDir(path).filePath(QStringLiteral("Screenshots"));
}

static QString queueDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/pending-copies");
}

static bool saveJsonFile(const QString &path, const QJsonObject &obj)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QSaveFile file(path);
    const QByteArray data = QJsonDocument(obj).toJson();
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
}

static QJsonObject loadJsonFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}

static bool mountAvailable(const QString &mount)
{
    if (mount.isEmpty()) return true;
    const QString expected = QDir::cleanPath(mount);
    for (const QStorageInfo &storage : QStorageInfo::mountedVolumes())
        if (storage.isValid() && storage.isReady() && QDir::cleanPath(storage.rootPath()) == expected)
            return true;
    return false;
}

static QByteArray fileHash(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return hash.addData(&file) ? hash.result() : QByteArray();
}

static bool mirrorFile(const QString &source, const QString &destination, const QString &mount)
{
    if (!mountAvailable(mount) || !QFileInfo(source).isFile()) return false;
    if (QDir::cleanPath(source) == QDir::cleanPath(destination)) return true;
    if (QFileInfo::exists(destination)) {
        const QByteArray hash = fileHash(source);
        return !hash.isEmpty() && hash == fileHash(destination);
    }
    if (!QDir().mkpath(QFileInfo(destination).absolutePath()) || !mountAvailable(mount))
        return false;
    QFile input(source);
    QSaveFile output(destination);
    if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly)) return false;
    while (!input.atEnd()) {
        const QByteArray bytes = input.read(1024 * 1024);
        if (bytes.isEmpty() || output.write(bytes) != bytes.size()) return false;
    }
    if (!mountAvailable(mount) || QFileInfo::exists(destination)) return false;
    return output.commit();
}

static QString mirrorRecordPath(const QString &source)
{
    const QByteArray id = QCryptographicHash::hash(QDir::cleanPath(source).toUtf8(), QCryptographicHash::Sha256).toHex();
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/mirror-records/") + QString::fromLatin1(id) + QStringLiteral(".json");
}

static bool removeVerifiedMirror(const QString &destination, const QString &mount, const QByteArray &hash)
{
    if (!QDir::isAbsolutePath(destination) || !mountAvailable(mount) || hash.isEmpty()) return false;
    if (!QFileInfo::exists(destination)) return true;
    if (!QFileInfo(destination).isFile() || QFileInfo(destination).isSymLink() || fileHash(destination) != hash) return false;
    return mountAvailable(mount) && QFile::remove(destination);
}

static int retryPendingCopies()
{
    QDir dir(queueDir());
    if (!dir.exists()) return 0;
    QLockFile lock(dir.filePath(QStringLiteral(".lock")));
    if (!lock.tryLock(0)) return 0;
    for (const QString &name : dir.entryList({QStringLiteral("*.json")}, QDir::Files)) {
        const QString job = dir.filePath(name);
        const QJsonObject obj = loadJsonFile(job);
        const QString source = obj.value(QStringLiteral("source")).toString();
        const QString destination = obj.value(QStringLiteral("destination")).toString();
        const QString mount = obj.value(QStringLiteral("mount")).toString();
        if (obj.value(QStringLiteral("operation")).toString() == QStringLiteral("delete")) {
            if (removeVerifiedMirror(destination, mount, QByteArray::fromHex(obj.value(QStringLiteral("sha256")).toString().toLatin1())))
                QFile::remove(job);
        } else if (QDir::isAbsolutePath(source) && QDir::isAbsolutePath(destination) &&
            mirrorFile(source, destination, mount)) {
            QFile::remove(job);
        }
    }
    return 0;
}

static QJsonObject readSettings();

static void deleteScreenshot(const QString &path, QWidget *parent = nullptr)
{
    if (!QFileInfo(path).isFile() || QFileInfo(path).isSymLink()) return;
    if (QMessageBox::question(parent, QStringLiteral("Delete screenshot?"),
        QStringLiteral("Move the local screenshot to the trash, permanently delete its matching second copy (if configured), and cancel pending copies?\n\n") + path) != QMessageBox::Yes)
        return;

    QDir dir(queueDir());
    if (!QDir().mkpath(dir.absolutePath())) {
        QMessageBox::warning(parent, QStringLiteral("KWinShot"), QStringLiteral("Could not access copy queue. Nothing was deleted."));
        return;
    }
    QLockFile lock(dir.filePath(QStringLiteral(".lock")));
    if (!lock.tryLock(2000)) {
        QMessageBox::warning(parent, QStringLiteral("KWinShot"), QStringLiteral("A second copy is being processed. Try deleting again in a moment."));
        return;
    }

    const QByteArray hash = fileHash(path);
    if (hash.isEmpty()) {
        QMessageBox::warning(parent, QStringLiteral("KWinShot"), QStringLiteral("Could not read the screenshot. Nothing was deleted."));
        return;
    }
    QList<QJsonObject> mirrors;
    QStringList copyJobs;
    const QString recordPath = mirrorRecordPath(path);
    const QJsonObject record = loadJsonFile(recordPath);
    if (record.value(QStringLiteral("source")).toString() == path) mirrors.append(record);
    for (const QString &name : dir.entryList({QStringLiteral("*.json")}, QDir::Files)) {
        const QString job = dir.filePath(name);
        const QJsonObject obj = loadJsonFile(job);
        if (obj.value(QStringLiteral("source")).toString() == path &&
            obj.value(QStringLiteral("operation")).toString() != QStringLiteral("delete")) {
            mirrors.append(obj);
            copyJobs.append(job);
        }
    }
    // Older captures predate persistent mirror metadata. Infer the matching
    // path only within the currently configured primary root and verify bytes.
    if (mirrors.isEmpty()) {
        const QJsonObject settings = readSettings();
        const QString root = QDir(expandHomePath(settings.value(QStringLiteral("save_directory")).toString(localScreenshotDir()))).absolutePath();
        const QString secondary = expandHomePath(settings.value(QStringLiteral("secondary_directory")).toString());
        const QString relative = QDir(root).relativeFilePath(path);
        if (QDir::isAbsolutePath(secondary) && relative != QStringLiteral("..") &&
            !relative.startsWith(QStringLiteral("../")) && !QDir::isAbsolutePath(relative)) {
            mirrors.append(QJsonObject{{QStringLiteral("source"), path},
                {QStringLiteral("destination"), QDir(secondary).filePath(relative)},
                {QStringLiteral("mount"), expandHomePath(settings.value(QStringLiteral("secondary_mount")).toString())}});
        }
    }

    if (!QFile::moveToTrash(path)) {
        QMessageBox::warning(parent, QStringLiteral("KWinShot"), QStringLiteral("Could not move the local screenshot to the trash. Second copies were not deleted."));
        return;
    }
    // The local source no longer exists, so a failed queue removal cannot
    // recreate the screenshot. The lock prevents a concurrent copy.
    for (const QString &job : copyJobs) QFile::remove(job);
    QStringList seen;
    bool queued = false, failed = false;
    for (const QJsonObject &mirror : mirrors) {
        const QString destination = mirror.value(QStringLiteral("destination")).toString();
        const QString mount = mirror.value(QStringLiteral("mount")).toString();
        if (!QDir::isAbsolutePath(destination) || QDir::cleanPath(destination) == QDir::cleanPath(path) || seen.contains(destination)) continue;
        seen.append(destination);
        if (removeVerifiedMirror(destination, mount, hash)) continue;
        if (mountAvailable(mount) && QFileInfo::exists(destination) && fileHash(destination) != hash) {
            failed = true; // never remove an unrelated file with the same name
            continue;
        }
        const QString job = dir.filePath(QUuid::createUuid().toString(QUuid::WithoutBraces) + QStringLiteral(".json"));
        if (saveJsonFile(job, {{QStringLiteral("operation"), QStringLiteral("delete")},
                {QStringLiteral("destination"), destination}, {QStringLiteral("mount"), mount},
                {QStringLiteral("sha256"), QString::fromLatin1(hash.toHex())}}))
            queued = true;
        else failed = true;
    }
    if (!failed) QFile::remove(recordPath);
    if (failed || queued) {
        QString detail = QStringLiteral("Local screenshot moved to trash.");
        if (queued) detail += QStringLiteral("\nSecond-copy deletion queued for retry when storage is available.");
        if (failed) detail += QStringLiteral("\nA second copy could not be deleted or did not match the original. Check it manually.");
        QMessageBox::information(parent, QStringLiteral("KWinShot"), detail);
    }
}

static void openScreenshotFolder(const QString &path)
{
    QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
}

static int screenshotNotification(const QString &path, const QString &detail)
{
    const QString program = QStandardPaths::findExecutable(QStringLiteral("notify-send"));
    if (program.isEmpty()) return 0;
    QProcess process;
    process.start(program, {QStringLiteral("--app-name=KWinShot"), QStringLiteral("--icon=camera-photo"),
        QStringLiteral("--expire-time=7000"), QStringLiteral("--wait"),
        QStringLiteral("--action=open=Open"), QStringLiteral("--action=folder=Open folder"),
        QStringLiteral("--action=delete=Delete"),
        QStringLiteral("Screenshot saved"), QFileInfo(path).fileName() + detail});
    if (!process.waitForStarted(1000)) return 0;
    // A separate helper waits for actions; capture itself never waits.
    if (!process.waitForFinished(120000)) {
        process.kill();
        process.waitForFinished(500);
        return 0;
    }
    const QString action = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    if (action == QStringLiteral("open")) QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    else if (action == QStringLiteral("folder")) openScreenshotFolder(path);
    else if (action == QStringLiteral("delete")) deleteScreenshot(path);
    return 0;
}

static bool recognizeText(const QImage &image, const Config &config)
{
    const QString executable = QStandardPaths::findExecutable(QStringLiteral("tesseract"));
    if (executable.isEmpty()) {
        QMessageBox::warning(nullptr, QStringLiteral("KWinShot OCR"), QStringLiteral("Install tesseract and a language pack first."));
        return false;
    }
    QTemporaryFile input(QDir::temp().filePath(QStringLiteral("kwinshot-ocr-XXXXXX.png")));
    if (!input.open() || !image.save(&input, "PNG") || !input.flush()) return false;
    input.close();
    QProcess process;
    process.start(executable, {input.fileName(), QStringLiteral("stdout"), QStringLiteral("-l"), config.ocrLanguage});
    if (!process.waitForStarted(1000) || !process.waitForFinished(60000)) {
        stopProcess(process);
        return false;
    }
    const QByteArray text = process.readAllStandardOutput().trimmed();
    if (process.exitCode() != 0 || text.isEmpty()) {
        QMessageBox::warning(nullptr, QStringLiteral("KWinShot OCR"), QStringLiteral("No text recognized, or the selected language pack is missing."));
        return false;
    }
    const bool ok = writeClipboard(text, QStringLiteral("text/plain;charset=utf-8"));
    if (ok && config.captureSound) playCaptureSound(config.soundVolume, config.soundStyle, config.soundFile);
    return ok;
}

static bool writeOutput(const QImage &image, const Config &config)
{
    if (config.output == Output::Clipboard) {
        const QByteArray png = imageToPng(image);
        if (png.isEmpty()) {
            return false;
        }
        const bool ok = writeClipboard(png);
        if (ok && config.captureSound) playCaptureSound(config.soundVolume, config.soundStyle, config.soundFile);
        return ok;
    }

    if (config.output == Output::Stdout) {
        QFile out;
        if (!out.open(stdout, QIODevice::WriteOnly)) {
            std::fprintf(stderr, "kwinshot: failed to open stdout\n");
            return false;
        }
        if (!image.save(&out, "PNG")) {
            std::fprintf(stderr, "kwinshot: failed to write PNG to stdout: %s\n", qPrintable(out.errorString()));
            return false;
        }
        return true;
    }

    const bool autosave = config.output == Output::Autosave;
    const QString path = autosave ? autosavePath(config) : config.filePath;
    if (path.isEmpty()) return false;
    const QByteArray format = autosave ? config.imageFormat.toLatin1() : QByteArray("png");
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        std::fprintf(stderr, "kwinshot: failed to open %s: %s\n", qPrintable(path), qPrintable(file.errorString()));
        return false;
    }
    QImageWriter writer(&file, format);
    if (format == "jpeg" || format == "webp") writer.setQuality(config.imageQuality);
    if (format == "png" && autosave) writer.setCompression(config.pngCompression);
    if (!writer.write(image) || !file.commit()) {
        std::fprintf(stderr, "kwinshot: failed to save %s: %s\n", qPrintable(path), qPrintable(writer.errorString()));
        return false;
    }

    QString detail;
    if (autosave && !config.secondaryDir.isEmpty()) {
        const QString relative = QDir(expandHomePath(config.autosaveDir)).relativeFilePath(path);
        const QString dest = QDir(expandHomePath(config.secondaryDir)).filePath(relative);
        if (QDir::cleanPath(path) != QDir::cleanPath(dest)) {
            if (!saveJsonFile(mirrorRecordPath(path), {{QStringLiteral("source"), path}, {QStringLiteral("destination"), dest}, {QStringLiteral("mount"), config.secondaryMount}}))
                std::fprintf(stderr, "kwinshot: could not record secondary destination\n");
            if (config.retryCopies) {
                const QString job = QDir(queueDir()).filePath(QUuid::createUuid().toString(QUuid::WithoutBraces) + QStringLiteral(".json"));
                if (saveJsonFile(job, {{QStringLiteral("source"), path}, {QStringLiteral("destination"), dest},
                    {QStringLiteral("mount"), config.secondaryMount}})) {
                    QProcess::startDetached(QCoreApplication::applicationFilePath(), {QStringLiteral("--sync-pending")});
                    detail = QStringLiteral("\nSecond copy queued.");
                } else {
                    detail = QStringLiteral("\nCould not queue second copy.");
                    std::fprintf(stderr, "kwinshot: could not queue secondary copy\n");
                }
            } else if (!mirrorFile(path, dest, config.secondaryMount)) {
                detail = QStringLiteral("\nSecond destination unavailable; local copy saved.");
                std::fprintf(stderr, "kwinshot: secondary copy failed\n");
            }
        }
    }
    if (config.captureSound) playCaptureSound(config.soundVolume, config.soundStyle, config.soundFile);
    if (config.copyToClipboard) {
        const QByteArray png = imageToPng(image);
        if (png.isEmpty() || !writeClipboard(png))
            std::fprintf(stderr, "kwinshot: saved screenshot, but clipboard copy failed\n");
    }
    if (autosave && config.notifications)
        QProcess::startDetached(QCoreApplication::applicationFilePath(), {QStringLiteral("--notify-saved"), path, detail});
    if (config.printPath) {
        std::printf("%s\n", qPrintable(path));
        std::fflush(stdout);
    }
    return true;
}


static QString cleanAppName(QString name)
{
    if (name.endsWith(QStringLiteral(".exe"), Qt::CaseInsensitive))
        name.chop(4);
    name.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]")), QStringLiteral("_"));
    return name.isEmpty() || name == QStringLiteral(".") || name == QStringLiteral("..")
        ? QStringLiteral("unknown") : name.left(120);
}

static QString focusedAppName()
{
    QProcess process;
    process.start(QStringLiteral("kdotool"), {QStringLiteral("getactivewindow"), QStringLiteral("getwindowpid")});
    if (!process.waitForStarted(500) || !process.waitForFinished(2000)) {
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished();
        }
        return QStringLiteral("unknown");
    }
    bool ok = false;
    const qint64 pid = QString::fromUtf8(process.readAllStandardOutput()).trimmed().toLongLong(&ok);
    if (!ok || pid <= 0 || process.exitCode() != 0)
        return QStringLiteral("unknown");
    const QString proc = QStringLiteral("/proc/%1/").arg(pid);
    QFile cmdline(proc + QStringLiteral("cmdline"));
    if (cmdline.open(QIODevice::ReadOnly)) {
        for (const QByteArray &arg : cmdline.readAll().split('\0')) {
            QString candidate = QString::fromUtf8(arg);
            if (candidate.endsWith(QStringLiteral(".exe"), Qt::CaseInsensitive)) {
                candidate.replace(QChar('\\'), QChar('/'));
                return cleanAppName(candidate.section(QChar('/'), -1));
            }
        }
    }
    const QString executable = QFileInfo(proc + QStringLiteral("exe")).symLinkTarget();
    return cleanAppName(QFileInfo(executable).fileName());
}

// Wayland clients cannot reliably query the global cursor position before
// receiving pointer events. Ask KWin via the existing kdotool dependency.
static QString runKdotool(const QStringList &arguments)
{
    QProcess process;
    process.start(QStringLiteral("kdotool"), arguments);
    if (!process.waitForStarted(1000) || !process.waitForFinished(6000)) {
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished();
        }
        return {};
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        std::fprintf(stderr, "kwinshot: kdotool: %s\n", process.readAllStandardError().constData());
        return {};
    }
    return QString::fromUtf8(process.readAllStandardOutput()).trimmed();
}

static QString monitorUnderCursor()
{
    const auto screens = QGuiApplication::screens();
    if (screens.size() == 1)
        return screens.first()->name();

    // Prefer KWin's own output lookup when the installed kdotool supports scripts.
    const QString name = runKdotool({QStringLiteral("kwinscript"), QStringLiteral("--inline"),
        QStringLiteral("var s=workspace.screenAt(workspace.cursorPos); if(s) output_result(s.name);")});
    for (const QScreen *screen : screens) {
        if (screen->name() == name)
            return name;
    }

    // Older kdotool releases expose cursor coordinates in shell format.
    const QString output = runKdotool({QStringLiteral("getmouselocation"), QStringLiteral("--shell")});
    const QRegularExpression xPattern(QStringLiteral("\\bX\\s*[=:]\\s*(-?\\d+(?:\\.\\d+)?)"), QRegularExpression::CaseInsensitiveOption);
    const QRegularExpression yPattern(QStringLiteral("\\bY\\s*[=:]\\s*(-?\\d+(?:\\.\\d+)?)"), QRegularExpression::CaseInsensitiveOption);
    const auto xMatch = xPattern.match(output);
    const auto yMatch = yPattern.match(output);
    if (!xMatch.hasMatch() || !yMatch.hasMatch()) {
        std::fprintf(stderr, "kwinshot: cursor query returned: %s\n", qPrintable(output));
        return {};
    }
    bool xOk = false, yOk = false;
    const double x = xMatch.captured(1).toDouble(&xOk);
    const double y = yMatch.captured(1).toDouble(&yOk);
    if (!xOk || !yOk)
        return {};
    const QScreen *screen = QGuiApplication::screenAt(QPoint(int(std::floor(x)), int(std::floor(y))));
    return screen ? screen->name() : QString();
}

static QString randomToken(int length)
{
    const QString alphabet = QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789");
    QString result;
    for (int i = 0; i < length; ++i)
        result += alphabet.at(QRandomGenerator::global()->bounded(int(alphabet.size())));
    return result;
}

static QString autosavePath(const Config &config)
{
    QString autosaveDirPath = expandHomePath(config.autosaveDir);
    if (autosaveDirPath.isEmpty()) {
        autosaveDirPath = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        if (autosaveDirPath.isEmpty()) {
            autosaveDirPath = QDir::homePath() + QStringLiteral("/Pictures");
        }
        autosaveDirPath = QDir(autosaveDirPath).filePath(QStringLiteral("Screenshots"));
    }

    const QDateTime now = QDateTime::currentDateTime();
    if (!config.folderTemplate.isEmpty())
        autosaveDirPath = QDir(autosaveDirPath).filePath(now.toString(config.folderTemplate));
    QDir screenshotsDir(autosaveDirPath);
    if (!screenshotsDir.exists() && !screenshotsDir.mkpath(QStringLiteral("."))) {
        std::fprintf(stderr, "kwinshot: failed to create screenshots directory: %s\n", qPrintable(screenshotsDir.path()));
        return {};
    }

    QString baseName = config.autosaveTemplate;
    baseName.replace(QStringLiteral("{app}"), config.appName);
    baseName.replace(QStringLiteral("{datetime}"), now.toString(QStringLiteral("yyyyMMdd_HHmmss")));
    baseName.replace(QStringLiteral("{date}"), now.toString(QStringLiteral("yyyyMMdd")));
    baseName.replace(QStringLiteral("{time}"), now.toString(QStringLiteral("HHmmss")));
    baseName.replace(QStringLiteral("{target}"), targetName(config.target));

    baseName.remove(QRegularExpression(QStringLiteral("\\.(png|jpe?g|webp)$"), QRegularExpression::CaseInsensitiveOption));
    const QString extension = config.imageFormat == QStringLiteral("jpeg") ? QStringLiteral(".jpg") : QStringLiteral(".") + config.imageFormat;

    const bool random = baseName.contains(QStringLiteral("{random}"));
    QString filePath;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        QString name = baseName;
        if (random)
            name.replace(QStringLiteral("{random}"), randomToken(config.randomLength));
        else if (attempt > 0)
            name += QStringLiteral("_%1").arg(attempt);
        filePath = screenshotsDir.filePath(name + extension);
        if (!QFile::exists(filePath))
            return filePath;
    }
    return {};
}

static bool saveImageWithDialog(const QImage &image, const Config &config)
{
    const QString filePath = QFileDialog::getSaveFileName(
        nullptr,
        QStringLiteral("Save Screenshot"),
        QDir::homePath() + QStringLiteral("/Pictures/kwinshot.png"),
        QStringLiteral("PNG Images (*.png)"));
    if (filePath.isEmpty()) {
        return true;
    }

    const QByteArray png = imageToPng(image);
    if (png.isEmpty()) {
        return false;
    }

    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly)) {
        std::fprintf(stderr, "kwinshot: failed to open output file: %s\n", qPrintable(filePath));
        return false;
    }

    if (file.write(png) != png.size()) {
        std::fprintf(stderr, "kwinshot: failed to write screenshot: %s\n", qPrintable(file.errorString()));
        return false;
    }

    if (!file.commit()) {
        std::fprintf(stderr, "kwinshot: failed to finalize output file: %s\n", qPrintable(file.errorString()));
        return false;
    }

    if (config.captureSound) playCaptureSound(config.soundVolume, config.soundStyle, config.soundFile);
    if (!writeClipboard(png)) {
        std::fprintf(stderr, "kwinshot: saved screenshot, but failed to copy it to clipboard\n");
    }

    return true;
}

static QString instanceLockPath()
{
    QString runtimePath = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtimePath.isEmpty()) {
        runtimePath = QDir::tempPath();
    }
    return QDir(runtimePath).filePath(QStringLiteral("kwinshot.lock"));
}

class SelectorWindow : public QWidget
{
public:
    SelectorWindow(QScreen *screen, QImage frozenBackground, QColor borderColor, SelectionState *selectionState)
        : QWidget(nullptr)
        , m_screenGeometry(screen ? screen->geometry() : QRect())
        , m_frozenBackground(std::move(frozenBackground))
        , m_borderColor(std::move(borderColor))
        , m_selectionState(selectionState)
    {
        setWindowFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool);
        setAttribute(Qt::WA_TranslucentBackground);
        setCursor(Qt::CrossCursor);
        setFocusPolicy(Qt::StrongFocus);
        setMouseTracking(true);

        if (screen) {
            setScreen(screen);
            setGeometry(screen->geometry());
        }
    }

    FrozenScreen frozenScreen() const
    {
        return FrozenScreen{m_screenGeometry, m_frozenBackground};
    }

    void showSelector()
    {
        if (QScreen *targetScreen = screen()) {
            setScreen(targetScreen);
            setGeometry(targetScreen->geometry());
            winId();
            if (QWindow *window = windowHandle()) {
                window->setScreen(targetScreen);
            }
        }

        showFullScreen();
        raise();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, false);

        if (!m_frozenBackground.isNull()) {
            painter.drawImage(rect(), m_frozenBackground);
        } else {
            painter.setCompositionMode(QPainter::CompositionMode_Source);
            painter.fillRect(rect(), QColor(0, 0, 0, 80));
        }

        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        painter.fillRect(rect(), QColor(0, 0, 0, 100));

        const QRect selection = globalSelectionRect().intersected(m_screenGeometry);
        if (!selection.isNull()) {
            const QRect localSelection = globalToLocal(selection);
            if (!m_frozenBackground.isNull()) {
                painter.drawImage(localSelection, m_frozenBackground, localSelection);
            } else {
                painter.setCompositionMode(QPainter::CompositionMode_Clear);
                painter.fillRect(localSelection, Qt::transparent);
                painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
            }

            QPen pen(m_borderColor, 2);
            pen.setCosmetic(true);
            painter.setPen(pen);
            painter.setBrush(Qt::NoBrush);
            QRectF borderRect(localSelection);
            borderRect = borderRect.intersected(QRectF(rect()));
            borderRect.adjust(1.0, 1.0, -1.0, -1.0);
            if (borderRect.width() > 0.0 && borderRect.height() > 0.0) {
                painter.drawRect(borderRect);
            }
        }

        drawActionButtons(painter);
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() != Qt::LeftButton) {
            hideSelectors();
            qApp->quit();
            return;
        }

        if (m_selectionState->awaitingAction) {
            const SelectionAction action = actionAt(event->position().toPoint());
            if (action != SelectionAction::None) {
                finishWithAction(action);
                return;
            }
        }

        m_selectionState->selecting = true;
        m_selectionState->accepted = false;
        m_selectionState->awaitingAction = false;
        m_selectionState->action = SelectionAction::None;
        m_selectionState->startGlobal = localToGlobal(event->position().toPoint());
        m_selectionState->currentGlobal = m_selectionState->startGlobal;
        updateSelectors();
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (!m_selectionState->selecting) {
            return;
        }

        m_selectionState->currentGlobal = localToGlobal(event->position().toPoint());
        updateSelectors();
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (!m_selectionState->selecting || event->button() != Qt::LeftButton) {
            return;
        }

        m_selectionState->currentGlobal = localToGlobal(event->position().toPoint());
        const QRect finalSelection = normalizedSelectionRect(m_selectionState->startGlobal, m_selectionState->currentGlobal);
        m_selectionState->selecting = false;
        if (finalSelection.width() <= 0 || finalSelection.height() <= 0) {
            m_selectionState->accepted = false;
            hideSelectors();
            qApp->quit();
            return;
        }

        if (!m_selectionState->chooseOutput) {
            m_selectionState->action = SelectionAction::Clipboard;
            m_selectionState->accepted = true;
            hideSelectors();
            qApp->quit();
            return;
        }

        m_selectionState->awaitingAction = true;
        updateSelectors();
    }

    void keyPressEvent(QKeyEvent *event) override
    {
        if (event->key() == Qt::Key_Escape) {
            m_selectionState->accepted = false;
            hideSelectors();
            qApp->quit();
            return;
        }

        if (!m_selectionState->awaitingAction) {
            return;
        }

        if (event->matches(QKeySequence::Copy)
            || event->key() == Qt::Key_Return
            || event->key() == Qt::Key_Enter) {
            finishWithAction(SelectionAction::Clipboard);
            return;
        }

        if (event->matches(QKeySequence::Save)) {
            finishWithAction(SelectionAction::Save);
            return;
        }
    }

private:
    QPoint localToGlobal(const QPoint &point) const
    {
        return m_screenGeometry.topLeft() + point;
    }

    QRect globalToLocal(const QRect &rect) const
    {
        return rect.translated(-m_screenGeometry.topLeft());
    }

    QRect globalSelectionRect() const
    {
        if (!m_selectionState || (!m_selectionState->selecting && !m_selectionState->awaitingAction && !m_selectionState->accepted)) {
            return {};
        }

        const QRect selection = normalizedSelectionRect(m_selectionState->startGlobal, m_selectionState->currentGlobal);
        if (selection.width() <= 0 || selection.height() <= 0) {
            return {};
        }

        return selection;
    }

    void updateSelectors()
    {
        for (SelectorWindow *window : m_selectionState->windows) {
            window->update();
        }
    }

    void hideSelectors()
    {
        for (SelectorWindow *window : m_selectionState->windows) {
            window->hide();
        }
    }

    void finishWithAction(SelectionAction action)
    {
        m_selectionState->action = action;
        m_selectionState->accepted = true;
        m_selectionState->awaitingAction = false;
        hideSelectors();
        qApp->quit();
    }

    QList<ActionButton> actionButtons() const
    {
        if (!m_selectionState->awaitingAction) {
            return {};
        }

        const QRect selection = globalSelectionRect().intersected(m_screenGeometry);
        if (selection.isNull()) {
            return {};
        }

        const QRect localSelection = globalToLocal(selection);
        const QFontMetrics metrics(qApp->font());
        const int height = qMax(34, metrics.height() + 16);
        const int buttonWidth = height;
        const int gap = 8;
        const int totalWidth = buttonWidth * 2 + gap;
        const int x = qBound(12, localSelection.center().x() - totalWidth / 2, qMax(12, width() - totalWidth - 12));
        int y = localSelection.bottom() + 12;
        if (y + height > this->height() - 12) {
            y = localSelection.top() - height - 12;
        }
        y = qBound(12, y, qMax(12, this->height() - height - 12));

        return {
            ActionButton{QRect(x, y, buttonWidth, height), QStringLiteral("Copy"), QStringLiteral("edit-copy"), SelectionAction::Clipboard},
            ActionButton{QRect(x + buttonWidth + gap, y, buttonWidth, height), QStringLiteral("Save"), QStringLiteral("document-save"), SelectionAction::Save},
        };
    }

    SelectionAction actionAt(const QPoint &point) const
    {
        for (const ActionButton &button : actionButtons()) {
            if (button.rect.contains(point)) {
                return button.action;
            }
        }

        return SelectionAction::None;
    }

    void drawActionButtons(QPainter &painter)
    {
        const QList<ActionButton> buttons = actionButtons();
        if (buttons.isEmpty()) {
            return;
        }

        QFont font = qApp->font();
        font.setBold(true);
        painter.setFont(font);
        painter.setRenderHint(QPainter::Antialiasing, true);

        for (const ActionButton &button : buttons) {
            QColor background = palette().color(QPalette::Window);
            background.setAlpha(230);
            QColor border = m_borderColor;
            border.setAlpha(240);

            painter.setPen(QPen(border, 1));
            painter.setBrush(background);
            painter.drawRoundedRect(button.rect, 6, 6);

            const QIcon icon = QIcon::fromTheme(button.iconName);
            if (!icon.isNull()) {
                icon.paint(&painter, button.rect.adjusted(8, 8, -8, -8), Qt::AlignCenter);
            } else {
                painter.setPen(palette().color(QPalette::WindowText));
                painter.drawText(button.rect, Qt::AlignCenter, button.label.left(1));
            }
        }

        painter.setRenderHint(QPainter::Antialiasing, false);
    }

    QRect m_screenGeometry;
    QImage m_frozenBackground;
    QColor m_borderColor;
    SelectionState *m_selectionState = nullptr;
};

static QImage cropFrozenSelection(const Selection &selection)
{
    if (selection.globalRect.isNull() || selection.frozenScreens.isEmpty()) {
        return {};
    }

    QImage image(selection.globalRect.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);

    QPainter painter(&image);
    bool painted = false;
    for (const FrozenScreen &screen : selection.frozenScreens) {
        if (screen.geometry.isEmpty()) {
            continue;
        }

        const QRect intersection = selection.globalRect.intersected(screen.geometry);
        if (intersection.isNull()) {
            continue;
        }

        if (screen.image.isNull()) {
            return {};
        }

        const double scaleX = double(screen.image.width()) / double(screen.geometry.width());
        const double scaleY = double(screen.image.height()) / double(screen.geometry.height());

        const double sourceLeft = double(intersection.x() - screen.geometry.x()) * scaleX;
        const double sourceTop = double(intersection.y() - screen.geometry.y()) * scaleY;
        const double sourceRight = double(intersection.x() + intersection.width() - screen.geometry.x()) * scaleX;
        const double sourceBottom = double(intersection.y() + intersection.height() - screen.geometry.y()) * scaleY;
        QRect sourceRect(
            int(std::floor(sourceLeft)),
            int(std::floor(sourceTop)),
            int(std::ceil(sourceRight) - std::floor(sourceLeft)),
            int(std::ceil(sourceBottom) - std::floor(sourceTop)));
        sourceRect = sourceRect.intersected(screen.image.rect());
        if (sourceRect.isNull()) {
            continue;
        }

        const QRect targetRect(intersection.topLeft() - selection.globalRect.topLeft(), intersection.size());
        painter.drawImage(targetRect, screen.image, sourceRect);
        painted = true;
    }

    if (!painted) {
        return {};
    }

    return image;
}

static Selection selectRegion(bool freeze, const QColor &borderColor, bool chooseOutput, bool includeCursor, bool debug)
{
    SelectionState selectionState;
    selectionState.chooseOutput = chooseOutput;
    QList<SelectorWindow *> selectors;
    const QList<QScreen *> screens = QGuiApplication::screens();

    for (QScreen *screen : screens) {
        if (debug && screen) {
            const QRect geometry = screen->geometry();
            std::fprintf(stderr,
                         "kwinshot: selector screen=%s geometry x=%d y=%d width=%d height=%d\n",
                         qPrintable(screen->name()),
                         geometry.x(),
                         geometry.y(),
                         geometry.width(),
                         geometry.height());
        }

        QImage background;
        if (freeze && screen) {
            background = captureScreen(screen->name(), includeCursor, false, debug);
        }

        auto *selector = new SelectorWindow(screen, background, borderColor, &selectionState);
        selectors.append(selector);
        selectionState.windows.append(selector);
        selector->showSelector();
    }

    if (selectors.isEmpty()) {
        return {};
    }

    QScreen *cursorScreen = QGuiApplication::screenAt(QCursor::pos());
    SelectorWindow *focusSelector = selectors.first();
    for (SelectorWindow *selector : selectors) {
        if (cursorScreen && selector->screen() == cursorScreen) {
            focusSelector = selector;
            break;
        }
    }
    focusSelector->activateWindow();
    focusSelector->setFocus();

    qApp->exec();

    Selection selection;
    if (selectionState.accepted) {
        selection.globalRect = normalizedSelectionRect(selectionState.startGlobal, selectionState.currentGlobal);
        selection.action = selectionState.action;
        for (SelectorWindow *selector : selectors) {
            const FrozenScreen frozenScreen = selector->frozenScreen();
            selection.frozenScreens.append(frozenScreen);
        }
    }

    qDeleteAll(selectors);
    return selection;
}

static QColor defaultBorderColor(const QApplication &app)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    const QColor accent = app.palette().color(QPalette::Accent);
    if (accent.isValid()) {
        return accent;
    }
#endif
    return app.palette().color(QPalette::Highlight);
}

static QString settingsPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
        + QStringLiteral("/kwinshot/config.json");
}

static QJsonObject readSettings()
{
    QFile file(settingsPath());
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QJsonObject obj = QJsonDocument::fromJson(file.readAll()).object();
    // Migrate the old fork's network-only default, preserving it as the mirror.
    if (!obj.contains(QStringLiteral("secondary_directory")) &&
        obj.value(QStringLiteral("save_directory")).toString() == QStringLiteral("/mnt/share/Screenshots")) {
        obj.insert(QStringLiteral("save_directory"), localScreenshotDir());
        obj.insert(QStringLiteral("secondary_directory"), QStringLiteral("/mnt/share/Screenshots"));
        obj.insert(QStringLiteral("secondary_mount"), QStringLiteral("/mnt/share"));
    }
    return obj;
}

static QString autostartPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
        + QStringLiteral("/autostart/net.local.kwinshot-tray.desktop");
}

static bool autostartEnabled()
{
    QFile file(autostartPath());
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray data = file.readAll();
    return !data.contains("Hidden=true") && !data.contains("X-GNOME-Autostart-enabled=false");
}

static bool setAutostart(bool enabled)
{
    const QString path = autostartPath();
    if (!enabled)
        return !QFile::exists(path) || QFile::remove(path);

    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    QSaveFile file(path);
    const QByteArray entry = "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=KWinShot Tray\n"
        "Comment=Start KWinShot in the system tray\n"
        "Exec=/usr/local/bin/kwinshot --tray\n"
        "Icon=camera-photo\n"
        "Terminal=false\n"
        "StartupNotify=false\n"
        "OnlyShowIn=KDE;\n";
    return file.open(QIODevice::WriteOnly) && file.write(entry) == entry.size() && file.commit();
}

static bool launchTray()
{
    return QProcess::startDetached(QCoreApplication::applicationFilePath(), {QStringLiteral("--tray")});
}

static QJsonObject defaultSettings()
{
    return {
        {QStringLiteral("save_directory"), localScreenshotDir()},
        {QStringLiteral("secondary_directory"), QString()},
        {QStringLiteral("secondary_mount"), QString()},
        {QStringLiteral("retry_copies"), true},
        {QStringLiteral("image_format"), QStringLiteral("png")},
        {QStringLiteral("image_quality"), 90},
        {QStringLiteral("png_compression"), 6},
        {QStringLiteral("debug_logging"), false},
        {QStringLiteral("notifications"), true},
        {QStringLiteral("sound_volume"), 50},
        {QStringLiteral("sound_style"), QStringLiteral("soft")},
        {QStringLiteral("sound_file"), QString()},
        {QStringLiteral("ocr_language"), QStringLiteral("eng")},
        {QStringLiteral("folder_template"), QStringLiteral("YYYY-MM")},
        {QStringLiteral("filename_template"), QStringLiteral("{app}_{random}")},
        {QStringLiteral("random_length"), 10},
        {QStringLiteral("copy_to_clipboard"), true},
        {QStringLiteral("capture_sound"), true},
        {QStringLiteral("freeze_screen"), true},
        {QStringLiteral("include_cursor"), false},
        {QStringLiteral("delay_ms"), 40},
        {QStringLiteral("border_color"), QString()}
    };
}

static int showSettings(QApplication &app)
{
    QDialog dialog;
    dialog.setWindowTitle(QStringLiteral("KWinShot Settings"));
    dialog.resize(820, 560);
    auto *layout = new QVBoxLayout(&dialog);
    auto *tabs = new QTabWidget(&dialog);
    layout->addWidget(tabs, 1);
    auto makeTab = [&](const QString &name) {
        auto *page = new QWidget;
        auto *form = new QFormLayout(page);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        form->setFormAlignment(Qt::AlignTop);
        auto *scroll = new QScrollArea(tabs);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidget(page);
        tabs->addTab(scroll, name);
        return form;
    };
    auto *generalForm = makeTab(QStringLiteral("General"));
    auto *savingForm = makeTab(QStringLiteral("Saving"));
    auto *captureForm = makeTab(QStringLiteral("Capture"));
    auto *feedbackForm = makeTab(QStringLiteral("Feedback"));
    auto *advancedForm = makeTab(QStringLiteral("Advanced"));
    auto *form = savingForm;

    auto *directory = new QLineEdit(&dialog);
    auto *browse = new QPushButton(QStringLiteral("Browse..."), &dialog);
    auto *directoryRow = new QWidget(&dialog);
    auto *directoryLayout = new QHBoxLayout(directoryRow);
    directoryLayout->setContentsMargins(0, 0, 0, 0);
    directoryLayout->addWidget(directory, 1);
    directoryLayout->addWidget(browse);
    form->addRow(QStringLiteral("Primary save directory:"), directoryRow);
    auto *secondary = new QLineEdit(&dialog);
    secondary->setPlaceholderText(QStringLiteral("Optional second copy destination"));
    auto *secondaryBrowse = new QPushButton(QStringLiteral("Browse..."), &dialog);
    auto *secondaryRow = new QWidget(&dialog);
    auto *secondaryLayout = new QHBoxLayout(secondaryRow);
    secondaryLayout->setContentsMargins(0, 0, 0, 0);
    secondaryLayout->addWidget(secondary, 1);
    secondaryLayout->addWidget(secondaryBrowse);
    form->addRow(QStringLiteral("Second directory:"), secondaryRow);
    auto *mount = new QLineEdit(&dialog);
    mount->setPlaceholderText(QStringLiteral("e.g. /mnt/share (optional)"));
    form->addRow(QStringLiteral("Required mount point:"), mount);
    auto *mountHint = new QLabel(QStringLiteral("For a network share, set its exact mount point so copies are not written to the empty local mount directory when disconnected."), &dialog);
    mountHint->setWordWrap(true);
    mountHint->setMinimumHeight(44);
    form->addRow(mountHint);
    auto *retry = new QCheckBox(QStringLiteral("Queue failed or offline second copies"), &dialog);
    form->addRow(retry);
    QObject::connect(secondaryBrowse, &QPushButton::clicked, &dialog, [&]() {
        const QString path = QFileDialog::getExistingDirectory(&dialog, QStringLiteral("Choose second screenshot directory"), expandHomePath(secondary->text()));
        if (!path.isEmpty()) secondary->setText(path);
    });
    auto *monthly = new QCheckBox(QStringLiteral("Create YYYY-MM subfolders"), &dialog);
    form->addRow(QStringLiteral("Folders:"), monthly);
    auto *filename = new QLineEdit(&dialog);
    form->addRow(QStringLiteral("Filename template:"), filename);
    auto *tokens = new QLabel(QStringLiteral("{app}  {random}  {datetime}\n{date}  {time}  {target}"), &dialog);
    tokens->setTextFormat(Qt::PlainText);
    tokens->setTextInteractionFlags(Qt::TextSelectableByMouse);
    tokens->setWordWrap(false);
    tokens->setMinimumSize(tokens->sizeHint());
    form->addRow(QStringLiteral("Available tokens:"), tokens);
    auto *length = new QSpinBox(&dialog);
    length->setRange(1, 64);
    form->addRow(QStringLiteral("Random characters:"), length);
    auto *format = new QComboBox(&dialog);
    format->addItem(QStringLiteral("PNG (lossless)"), QStringLiteral("png"));
    if (QImageWriter::supportedImageFormats().contains("jpeg")) format->addItem(QStringLiteral("JPEG"), QStringLiteral("jpeg"));
    if (QImageWriter::supportedImageFormats().contains("webp")) format->addItem(QStringLiteral("WebP"), QStringLiteral("webp"));
    form->addRow(QStringLiteral("Image format:"), format);
    auto *quality = new QSpinBox(&dialog);
    quality->setRange(1, 100);
    quality->setSuffix(QStringLiteral("%"));
    form->addRow(QStringLiteral("JPEG / WebP quality:"), quality);
    auto *compression = new QSpinBox(&dialog);
    compression->setRange(0, 9);
    compression->setToolTip(QStringLiteral("0 = fastest, 9 = highest compression; PNG remains lossless."));
    form->addRow(QStringLiteral("PNG compression:"), compression);
    auto *preview = new QLineEdit(&dialog);
    preview->setReadOnly(true);
    preview->setMinimumWidth(280);
    form->addRow(QStringLiteral("Example path:"), preview);
    auto *target = new QComboBox(&dialog);
    target->addItem(QStringLiteral("Rectangular region"), QStringLiteral("region"));
    target->addItem(QStringLiteral("Active window"), QStringLiteral("active-window"));
    target->addItem(QStringLiteral("Current screen"), QStringLiteral("fullscreen"));
    target->addItem(QStringLiteral("All screens"), QStringLiteral("workspace"));
    form->addRow(QStringLiteral("Preview capture mode:"), target);
    target->setCurrentIndex(2);
    form = captureForm;
    auto *clipboard = new QCheckBox(QStringLiteral("Copy saved screenshots to clipboard"), &dialog);
    form->addRow(clipboard);
    form = feedbackForm;
    auto *sound = new QCheckBox(QStringLiteral("Play a sound after capture"), &dialog);
    auto *testSound = new QPushButton(QStringLiteral("Preview sound"), &dialog);
    auto *soundRow = new QWidget(&dialog);
    auto *soundLayout = new QHBoxLayout(soundRow);
    soundLayout->setContentsMargins(0, 0, 0, 0);
    soundLayout->addWidget(sound, 1);
    soundLayout->addWidget(testSound);
    form->addRow(soundRow);
    auto *volume = new QSlider(Qt::Horizontal, &dialog);
    volume->setRange(0, 100);
    auto *volumeLabel = new QLabel(&dialog);
    auto *volumeRow = new QWidget(&dialog);
    auto *volumeLayout = new QHBoxLayout(volumeRow);
    volumeLayout->setContentsMargins(0, 0, 0, 0);
    volumeLayout->addWidget(volume, 1);
    volumeLayout->addWidget(volumeLabel);
    form->addRow(QStringLiteral("Sound volume:"), volumeRow);
    QObject::connect(volume, &QSlider::valueChanged, &dialog, [=](int value) {
        volumeLabel->setText(QString::number(value) + QStringLiteral("%"));
    });
    auto *soundStyle = new QComboBox(&dialog);
    soundStyle->addItem(QStringLiteral("Soft confirmation"), QStringLiteral("soft"));
    soundStyle->addItem(QStringLiteral("Shutter-style tone"), QStringLiteral("shutter"));
    soundStyle->addItem(QStringLiteral("Chime"), QStringLiteral("chime"));
    soundStyle->addItem(QStringLiteral("Custom WAV"), QStringLiteral("custom"));
    form->addRow(QStringLiteral("Sound:"), soundStyle);
    auto *soundFile = new QLineEdit(&dialog);
    auto *soundBrowse = new QPushButton(QStringLiteral("Browse..."), &dialog);
    auto *customRow = new QWidget(&dialog);
    auto *customLayout = new QHBoxLayout(customRow);
    customLayout->setContentsMargins(0, 0, 0, 0);
    customLayout->addWidget(soundFile, 1);
    customLayout->addWidget(soundBrowse);
    form->addRow(QStringLiteral("Custom audio file:"), customRow);
    QObject::connect(soundStyle, &QComboBox::currentIndexChanged, &dialog, [&]() {
        customRow->setEnabled(soundStyle->currentData().toString() == QStringLiteral("custom"));
    });
    QObject::connect(soundBrowse, &QPushButton::clicked, &dialog, [&]() {
        const QString path = QFileDialog::getOpenFileName(&dialog, QStringLiteral("Choose capture sound"), soundFile->text(), QStringLiteral("WAV audio (*.wav)"));
        if (!path.isEmpty()) soundFile->setText(path);
    });
    QObject::connect(testSound, &QPushButton::clicked, &dialog, [&]() {
        QString error;
        if (!playCaptureSound(volume->value(), soundStyle->currentData().toString(), soundFile->text(), &error))
            QMessageBox::warning(&dialog, QStringLiteral("Sound preview failed"), error);
    });
    auto *notifications = new QCheckBox(QStringLiteral("Show desktop notification after saving"), &dialog);
    form->addRow(notifications);
    auto *notificationHint = new QLabel(QStringLiteral("Notifications offer Open, Open folder and Delete actions (requires notify-send)."), &dialog);
    notificationHint->setWordWrap(true);
    notificationHint->setMinimumHeight(40);
    form->addRow(notificationHint);
    form = captureForm;
    auto *freeze = new QCheckBox(QStringLiteral("Freeze screen during region selection"), &dialog);
    form->addRow(freeze);
    auto *cursor = new QCheckBox(QStringLiteral("Include mouse cursor"), &dialog);
    form->addRow(cursor);
    auto *delay = new QSpinBox(&dialog);
    delay->setRange(0, 10000);
    delay->setSuffix(QStringLiteral(" ms"));
    form->addRow(QStringLiteral("Live capture delay:"), delay);
    auto *color = new QLineEdit(&dialog);
    color->setPlaceholderText(QStringLiteral("Use system accent color"));
    auto *pickColor = new QPushButton(QStringLiteral("Choose..."), &dialog);
    auto *colorRow = new QWidget(&dialog);
    auto *colorLayout = new QHBoxLayout(colorRow);
    colorLayout->setContentsMargins(0, 0, 0, 0);
    colorLayout->addWidget(color, 1);
    colorLayout->addWidget(pickColor);
    form->addRow(QStringLiteral("Selection border:"), colorRow);
    form = generalForm;
    auto *autostart = new QCheckBox(QStringLiteral("Start KWinShot in the system tray at login"), &dialog);
    auto *startTray = new QPushButton(QStringLiteral("Show tray icon now"), &dialog);
    form->addRow(autostart);
    form->addRow(startTray);
    QObject::connect(startTray, &QPushButton::clicked, &dialog, [&]() {
        if (!launchTray())
            QMessageBox::warning(&dialog, QStringLiteral("KWinShot"), QStringLiteral("Could not launch the tray process."));
    });
    auto *shortcut = new QLabel(QStringLiteral("Keyboard shortcuts are configurable in KDE System Settings > Keyboard > Shortcuts > KWinShot."), &dialog);
    shortcut->setWordWrap(true);
    shortcut->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    form->addRow(shortcut);
    auto *historyButton = new QPushButton(QStringLiteral("Screenshot history"), &dialog);
    form->addRow(historyButton);
    QObject::connect(historyButton, &QPushButton::clicked, &dialog, []() {
        QProcess::startDetached(QCoreApplication::applicationFilePath(), {QStringLiteral("--history")});
    });
    form = advancedForm;
    auto *debugLogging = new QCheckBox(QStringLiteral("Enable debug output (terminal / session log)"), &dialog);
    form->addRow(debugLogging);
    auto *ocrLanguage = new QLineEdit(&dialog);
    form->addRow(QStringLiteral("OCR language:"), ocrLanguage);
    auto *ocrHint = new QLabel(QStringLiteral("Offline OCR uses Tesseract. Use eng for English, hun for Hungarian, or eng+hun for both. Assign Extract Text from Region in KDE Shortcuts."), &dialog);
    ocrHint->setWordWrap(true);
    ocrHint->setMinimumHeight(54);
    form->addRow(ocrHint);
    auto *queueStatus = new QLabel(&dialog);
    form->addRow(QStringLiteral("Pending second copies:"), queueStatus);
    auto *retryButton = new QPushButton(QStringLiteral("Retry pending copies now"), &dialog);
    form->addRow(retryButton);
    auto refreshQueue = [=]() { queueStatus->setText(QString::number(QDir(queueDir()).entryList({QStringLiteral("*.json")}, QDir::Files).size())); };
    auto *queueTimer = new QTimer(&dialog);
    QObject::connect(queueTimer, &QTimer::timeout, &dialog, refreshQueue);
    queueTimer->start(2000);
    refreshQueue();
    QObject::connect(retryButton, &QPushButton::clicked, &dialog, []() { QProcess::startDetached(QCoreApplication::applicationFilePath(), {QStringLiteral("--sync-pending")}); });
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel | QDialogButtonBox::RestoreDefaults, &dialog);
    layout->addWidget(buttons);

    const QString sample = randomToken(64);
    auto refresh = [&]() {
        const QDateTime now = QDateTime::currentDateTime();
        QString name = filename->text();
        name.replace(QStringLiteral("{app}"), QStringLiteral("GTA5_Enhanced"));
        name.replace(QStringLiteral("{random}"), sample.left(length->value()));
        name.replace(QStringLiteral("{datetime}"), now.toString(QStringLiteral("yyyyMMdd_HHmmss")));
        name.replace(QStringLiteral("{date}"), now.toString(QStringLiteral("yyyyMMdd")));
        name.replace(QStringLiteral("{time}"), now.toString(QStringLiteral("HHmmss")));
        name.replace(QStringLiteral("{target}"), target->currentData().toString());
        name.remove(QRegularExpression(QStringLiteral("\\.(png|jpe?g|webp)$"), QRegularExpression::CaseInsensitiveOption));
        const QString selectedFormat = format->currentData().toString();
        name += selectedFormat == QStringLiteral("jpeg") ? QStringLiteral(".jpg") : QStringLiteral(".") + selectedFormat;
        quality->setEnabled(selectedFormat != QStringLiteral("png"));
        compression->setEnabled(selectedFormat == QStringLiteral("png"));
        QDir dir(expandHomePath(directory->text()));
        if (monthly->isChecked())
            dir = QDir(dir.filePath(now.toString(QStringLiteral("yyyy-MM"))));
        const QString path = dir.filePath(name);
        preview->setText(path);
        preview->setCursorPosition(0);
        preview->setToolTip(path);
    };
    auto populate = [&](const QJsonObject &obj) {
        const QJsonObject defaults = defaultSettings();
        auto value = [&](const QString &key) { return obj.contains(key) ? obj.value(key) : defaults.value(key); };
        directory->setText(value(QStringLiteral("save_directory")).toString());
        secondary->setText(value(QStringLiteral("secondary_directory")).toString());
        mount->setText(value(QStringLiteral("secondary_mount")).toString());
        retry->setChecked(value(QStringLiteral("retry_copies")).toBool(true));
        format->setCurrentIndex(qMax(0, format->findData(value(QStringLiteral("image_format")).toString())));
        quality->setValue(value(QStringLiteral("image_quality")).toInt(90));
        compression->setValue(value(QStringLiteral("png_compression")).toInt(6));
        debugLogging->setChecked(value(QStringLiteral("debug_logging")).toBool(false));
        notifications->setChecked(value(QStringLiteral("notifications")).toBool(true));
        volume->setValue(value(QStringLiteral("sound_volume")).toInt(50));
        volumeLabel->setText(QString::number(volume->value()) + QStringLiteral("%"));
        soundStyle->setCurrentIndex(qMax(0, soundStyle->findData(value(QStringLiteral("sound_style")).toString())));
        soundFile->setText(value(QStringLiteral("sound_file")).toString());
        customRow->setEnabled(soundStyle->currentData().toString() == QStringLiteral("custom"));
        ocrLanguage->setText(value(QStringLiteral("ocr_language")).toString());
        monthly->setChecked(!value(QStringLiteral("folder_template")).toString().isEmpty());
        filename->setText(value(QStringLiteral("filename_template")).toString());
        length->setValue(value(QStringLiteral("random_length")).toInt(10));
        clipboard->setChecked(value(QStringLiteral("copy_to_clipboard")).toBool(true));
        sound->setChecked(value(QStringLiteral("capture_sound")).toBool(true));
        freeze->setChecked(value(QStringLiteral("freeze_screen")).toBool(true));
        cursor->setChecked(value(QStringLiteral("include_cursor")).toBool(false));
        delay->setValue(value(QStringLiteral("delay_ms")).toInt(40));
        color->setText(value(QStringLiteral("border_color")).toString());
        target->setCurrentIndex(2);
        refresh();
    };
    QObject::connect(directory, &QLineEdit::textChanged, &dialog, refresh);
    QObject::connect(filename, &QLineEdit::textChanged, &dialog, refresh);
    QObject::connect(monthly, &QCheckBox::toggled, &dialog, refresh);
    QObject::connect(length, &QSpinBox::valueChanged, &dialog, refresh);
    QObject::connect(target, &QComboBox::currentIndexChanged, &dialog, refresh);
    QObject::connect(format, &QComboBox::currentIndexChanged, &dialog, refresh);
    QObject::connect(browse, &QPushButton::clicked, &dialog, [&]() {
        const QString path = QFileDialog::getExistingDirectory(&dialog, QStringLiteral("Choose screenshot directory"), expandHomePath(directory->text()));
        if (!path.isEmpty()) directory->setText(path);
    });
    QObject::connect(pickColor, &QPushButton::clicked, &dialog, [&]() {
        const QColor chosen = QColorDialog::getColor(color->text().isEmpty() ? defaultBorderColor(app) : QColor(color->text()), &dialog);
        if (chosen.isValid()) color->setText(chosen.name());
    });
    QObject::connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked, &dialog, [&]() { populate(defaultSettings()); autostart->setChecked(false); });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&]() {
        const QString path = expandHomePath(directory->text().trimmed());
        const QString name = filename->text().trimmed();
        if (path.isEmpty() || !QDir::isAbsolutePath(path) || name.isEmpty() || name.contains(QChar('/')) || name.contains(QChar('\\')) ||
            (!color->text().trimmed().isEmpty() && !QColor(color->text().trimmed()).isValid())) {
            QMessageBox::warning(&dialog, QStringLiteral("Invalid settings"), QStringLiteral("Choose an absolute directory, a filename without slashes and a valid color (or leave it blank)."));
            return;
        }
        const QString secondPath = secondary->text().trimmed().isEmpty() ? QString() : QDir::cleanPath(expandHomePath(secondary->text().trimmed()));
        const QString mountPath = mount->text().trimmed().isEmpty() ? QString() : QDir::cleanPath(expandHomePath(mount->text().trimmed()));
        if ((!secondPath.isEmpty() && (!QDir::isAbsolutePath(secondPath) || QDir::cleanPath(path) == secondPath)) ||
            (!mountPath.isEmpty() && (!QDir::isAbsolutePath(mountPath) || !(secondPath == mountPath || secondPath.startsWith(mountPath + QStringLiteral("/"))))) ||
            !QRegularExpression(QStringLiteral("^[A-Za-z0-9_]+(\\+[A-Za-z0-9_]+)*$")).match(ocrLanguage->text()).hasMatch() ||
            (soundStyle->currentData().toString() == QStringLiteral("custom") && !QFileInfo(soundFile->text()).isFile())) {
            QMessageBox::warning(&dialog, QStringLiteral("Invalid settings"), QStringLiteral("Check the second directory, required mount point, OCR language and custom sound file."));
            return;
        }
        QJsonObject obj = readSettings();
        obj.insert(QStringLiteral("secondary_directory"), secondPath);
        obj.insert(QStringLiteral("secondary_mount"), mountPath);
        obj.insert(QStringLiteral("retry_copies"), retry->isChecked());
        obj.insert(QStringLiteral("image_format"), format->currentData().toString());
        obj.insert(QStringLiteral("image_quality"), quality->value());
        obj.insert(QStringLiteral("png_compression"), compression->value());
        obj.insert(QStringLiteral("debug_logging"), debugLogging->isChecked());
        obj.insert(QStringLiteral("notifications"), notifications->isChecked());
        obj.insert(QStringLiteral("sound_volume"), volume->value());
        obj.insert(QStringLiteral("sound_style"), soundStyle->currentData().toString());
        obj.insert(QStringLiteral("sound_file"), soundFile->text());
        obj.insert(QStringLiteral("ocr_language"), ocrLanguage->text());
        obj.insert(QStringLiteral("save_directory"), path);
        obj.insert(QStringLiteral("folder_template"), monthly->isChecked() ? QStringLiteral("YYYY-MM") : QString());
        obj.insert(QStringLiteral("filename_template"), name);
        obj.insert(QStringLiteral("random_length"), length->value());
        obj.insert(QStringLiteral("copy_to_clipboard"), clipboard->isChecked());
        obj.insert(QStringLiteral("capture_sound"), sound->isChecked());
        obj.insert(QStringLiteral("freeze_screen"), freeze->isChecked());
        obj.insert(QStringLiteral("include_cursor"), cursor->isChecked());
        obj.insert(QStringLiteral("delay_ms"), delay->value());
        obj.insert(QStringLiteral("border_color"), color->text().trimmed());
        obj.remove(QStringLiteral("capture_target"));
        QSaveFile file(settingsPath());
        const QByteArray data = QJsonDocument(obj).toJson(QJsonDocument::Indented);
        if (!QDir().mkpath(QFileInfo(settingsPath()).absolutePath()) || !file.open(QIODevice::WriteOnly) ||
            file.write(data) != data.size() || !file.commit()) {
            QMessageBox::critical(&dialog, QStringLiteral("Cannot save settings"), QStringLiteral("Could not write ") + settingsPath());
            return;
        }
        if (!setAutostart(autostart->isChecked())) {
            QMessageBox::warning(&dialog, QStringLiteral("KWinShot"), QStringLiteral("Capture settings were saved, but the login startup entry could not be updated."));
            return;
        }
        if (autostart->isChecked() && !launchTray())
            QMessageBox::warning(&dialog, QStringLiteral("KWinShot"), QStringLiteral("Login startup was enabled, but the tray process could not be launched now."));
        dialog.accept();
    });
    populate(readSettings());
    autostart->setChecked(autostartEnabled());
    dialog.exec();
    return 0;
}

static int showHistory()
{
    QDialog dialog;
    dialog.setWindowTitle(QStringLiteral("KWinShot Screenshot History"));
    dialog.resize(940, 620);
    auto *layout = new QVBoxLayout(&dialog);
    auto *filters = new QHBoxLayout;
    layout->addLayout(filters);
    auto *search = new QLineEdit(&dialog);
    search->setPlaceholderText(QStringLiteral("Search filename, application or date..."));
    filters->addWidget(search, 1);
    auto *apps = new QComboBox(&dialog);
    filters->addWidget(apps);
    auto *reload = new QPushButton(QStringLiteral("Refresh"), &dialog);
    filters->addWidget(reload);
    auto *list = new QListWidget(&dialog);
    list->setViewMode(QListView::IconMode);
    list->setResizeMode(QListView::Adjust);
    list->setMovement(QListView::Static);
    list->setIconSize(QSize(150, 100));
    list->setGridSize(QSize(190, 155));
    list->setWordWrap(true);
    layout->addWidget(list, 1);
    auto *status = new QLabel(&dialog);
    status->setTextFormat(Qt::PlainText);
    layout->addWidget(status);
    auto *actions = new QHBoxLayout;
    layout->addLayout(actions);
    auto *open = new QPushButton(QStringLiteral("Open"), &dialog);
    auto *folder = new QPushButton(QStringLiteral("Open folder"), &dialog);
    auto *copy = new QPushButton(QStringLiteral("Copy path"), &dialog);
    auto *remove = new QPushButton(QStringLiteral("Delete"), &dialog);
    auto *close = new QPushButton(QStringLiteral("Close"), &dialog);
    for (auto *button : {open, folder, copy, remove}) actions->addWidget(button);
    actions->addStretch();
    actions->addWidget(close);
    QList<QFileInfo> files;
    auto appName = [](const QFileInfo &info) {
        QString name = info.completeBaseName();
        name.remove(QRegularExpression(QStringLiteral("_[A-Za-z0-9]+$")));
        return name;
    };
    auto selected = [&]() {
        return list->currentItem() ? list->currentItem()->data(Qt::UserRole).toString() : QString();
    };
    auto refresh = [&]() {
        list->clear();
        const QString query = search->text().trimmed();
        const QString application = apps->currentData().toString();
        int count = 0;
        for (const QFileInfo &info : files) {
            const QString date = info.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm"));
            if ((!application.isEmpty() && appName(info) != application) ||
                (!query.isEmpty() && !info.fileName().contains(query, Qt::CaseInsensitive) && !date.contains(query)))
                continue;
            if (count++ >= 300) continue;
            QImageReader reader(info.absoluteFilePath());
            const QSize size = reader.size();
            if (size.isValid()) reader.setScaledSize(size.scaled(QSize(150, 100), Qt::KeepAspectRatio));
            const QImage thumbnail = reader.read();
            auto *item = new QListWidgetItem(QIcon(QPixmap::fromImage(thumbnail)), info.fileName() + QStringLiteral("\n") + date, list);
            item->setData(Qt::UserRole, info.absoluteFilePath());
            item->setToolTip(info.absoluteFilePath());
        }
        status->setText(QStringLiteral("%1 matching screenshots (showing up to 300). Application filter inferred from filenames.").arg(count));
    };
    auto scan = [&]() {
        files.clear();
        const QString root = expandHomePath(readSettings().value(QStringLiteral("save_directory")).toString(localScreenshotDir()));
        QDirIterator it(root, {QStringLiteral("*.png"), QStringLiteral("*.jpg"), QStringLiteral("*.jpeg"), QStringLiteral("*.webp")}, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
        QStringList names;
        while (it.hasNext()) {
            it.next();
            const QFileInfo info = it.fileInfo();
            files.append(info);
            names.append(appName(info));
        }
        std::sort(files.begin(), files.end(), [](const QFileInfo &a, const QFileInfo &b) { return a.lastModified() > b.lastModified(); });
        names.removeDuplicates();
        names.sort(Qt::CaseInsensitive);
        apps->blockSignals(true);
        apps->clear();
        apps->addItem(QStringLiteral("All applications"), QString());
        for (const QString &name : names) apps->addItem(name, name);
        apps->blockSignals(false);
        refresh();
    };
    QTimer filterTimer(&dialog);
    filterTimer.setSingleShot(true);
    QObject::connect(&filterTimer, &QTimer::timeout, &dialog, refresh);
    QObject::connect(search, &QLineEdit::textChanged, &dialog, [&]() { filterTimer.start(250); });
    QObject::connect(apps, &QComboBox::currentIndexChanged, &dialog, refresh);
    QObject::connect(reload, &QPushButton::clicked, &dialog, scan);
    QObject::connect(open, &QPushButton::clicked, &dialog, [&]() {
        if (!selected().isEmpty()) QDesktopServices::openUrl(QUrl::fromLocalFile(selected()));
    });
    QObject::connect(list, &QListWidget::itemDoubleClicked, &dialog, [&](QListWidgetItem *item) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(item->data(Qt::UserRole).toString()));
    });
    QObject::connect(folder, &QPushButton::clicked, &dialog, [&]() { if (!selected().isEmpty()) openScreenshotFolder(selected()); });
    QObject::connect(copy, &QPushButton::clicked, &dialog, [&]() { if (!selected().isEmpty()) QApplication::clipboard()->setText(selected()); });
    QObject::connect(remove, &QPushButton::clicked, &dialog, [&]() { if (!selected().isEmpty()) { deleteScreenshot(selected(), &dialog); scan(); } });
    QObject::connect(close, &QPushButton::clicked, &dialog, &QDialog::accept);
    scan();
    dialog.exec();
    return 0;
}

static int runTray(QApplication &app)
{
    // Do not share the screenshot lock: keyboard shortcuts and tray captures
    // are short-lived separate processes, even while the tray is running.
    QLockFile trayLock(instanceLockPath() + QStringLiteral(".tray"));
    if (!trayLock.tryLock(0))
        return 0;

    app.setQuitOnLastWindowClosed(false);
    const QIcon icon = QIcon::fromTheme(QStringLiteral("camera-photo"),
        app.style()->standardIcon(QStyle::SP_DesktopIcon));
    QSystemTrayIcon tray(icon);
    tray.setToolTip(QStringLiteral("KWinShot"));
    QMenu menu;

    auto launch = [](const QStringList &arguments) {
        if (!QProcess::startDetached(QCoreApplication::applicationFilePath(), arguments))
            QMessageBox::warning(nullptr, QStringLiteral("KWinShot"), QStringLiteral("Could not launch KWinShot."));
    };
    auto capture = [&](const QString &target) {
        // Give the tray menu a moment to close before capturing.
        QTimer::singleShot(250, &tray, [launch, target]() {
            launch({target, QStringLiteral("--capture")});
        });
    };

    auto *monitor = menu.addAction(QStringLiteral("Capture monitor under cursor"));
    auto *region = menu.addAction(QStringLiteral("Capture rectangular region"));
    auto *workspace = menu.addAction(QStringLiteral("Capture all monitors"));
    QObject::connect(monitor, &QAction::triggered, &tray, [&]() { capture(QStringLiteral("fullscreen")); });
    QObject::connect(region, &QAction::triggered, &tray, [&]() { capture(QStringLiteral("region")); });
    QObject::connect(workspace, &QAction::triggered, &tray, [&]() { capture(QStringLiteral("workspace")); });
    auto *ocr = menu.addAction(QStringLiteral("Extract text from region (OCR)"));
    QObject::connect(ocr, &QAction::triggered, &tray, [&]() {
        QTimer::singleShot(250, &tray, [launch]() { launch({QStringLiteral("region"), QStringLiteral("--ocr")}); });
    });
    menu.addSeparator();
    auto *history = menu.addAction(QStringLiteral("Screenshot history"));
    QObject::connect(history, &QAction::triggered, &tray, [&]() { launch({QStringLiteral("--history")}); });
    auto *sync = menu.addAction(QStringLiteral("Retry pending second copies"));
    QObject::connect(sync, &QAction::triggered, &tray, [&]() { launch({QStringLiteral("--sync-pending")}); });
    QTimer syncTimer;
    QObject::connect(&syncTimer, &QTimer::timeout, &tray, []() {
        if (!QDir(queueDir()).entryList({QStringLiteral("*.json")}, QDir::Files).isEmpty())
            QProcess::startDetached(QCoreApplication::applicationFilePath(), {QStringLiteral("--sync-pending")});
    });
    syncTimer.start(60000);
    if (!QDir(queueDir()).entryList({QStringLiteral("*.json")}, QDir::Files).isEmpty())
        QProcess::startDetached(QCoreApplication::applicationFilePath(), {QStringLiteral("--sync-pending")});
    auto *settings = menu.addAction(QStringLiteral("Settings"));
    QObject::connect(settings, &QAction::triggered, &tray, [&]() { launch({QStringLiteral("--settings")}); });
    auto *folder = menu.addAction(QStringLiteral("Open screenshots folder"));
    QObject::connect(folder, &QAction::triggered, &tray, []() {
        const QString path = expandHomePath(readSettings().value(QStringLiteral("save_directory"))
            .toString(localScreenshotDir()));
        if (!QDir(path).exists() || !QDesktopServices::openUrl(QUrl::fromLocalFile(path)))
            QMessageBox::warning(nullptr, QStringLiteral("KWinShot"), QStringLiteral("Could not open screenshot directory: ") + path);
    });
    menu.addSeparator();
    auto *quit = menu.addAction(QStringLiteral("Quit tray"));
    QObject::connect(quit, &QAction::triggered, &app, &QApplication::quit);
    tray.setContextMenu(&menu);
    QObject::connect(&tray, &QSystemTrayIcon::activated, &tray, [&](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
            launch({QStringLiteral("--settings")});
    });
    tray.show();
    return app.exec();
}

static Config parseConfig(QApplication &app)
{
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Fast KWin-native screenshots."));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption(QCommandLineOption(QStringLiteral("history"), QStringLiteral("Open screenshot history.")));
    parser.addOption(QCommandLineOption(QStringLiteral("sync-pending"), QStringLiteral("Retry queued second copies.")));
    parser.addOption(QCommandLineOption(QStringLiteral("tray"), QStringLiteral("Show the system tray icon.")));
    parser.addOption(QCommandLineOption(QStringLiteral("settings"), QStringLiteral("Open graphical settings.")));
    QCommandLineOption configuredOption(QStringLiteral("capture"), QStringLiteral("Capture using the saved GUI settings."));
    parser.addOption(configuredOption);
    QCommandLineOption ocrOption(QStringLiteral("ocr"), QStringLiteral("Extract region text to the clipboard using Tesseract."));
    parser.addOption(ocrOption);

    QCommandLineOption fileOption(QStringList{QStringLiteral("f"), QStringLiteral("file")},
                                  QStringLiteral("Write PNG to file."),
                                  QStringLiteral("path"));
    QCommandLineOption stdoutOption(QStringLiteral("stdout"), QStringLiteral("Write PNG to stdout."));
    QCommandLineOption clipboardOption(QStringLiteral("clipboard"), QStringLiteral("Copy PNG to clipboard."));
    QCommandLineOption autosaveOption(QStringLiteral("autosave"),
                                      QStringLiteral("Write PNG to the configured screenshot directory."));
    QCommandLineOption autosaveDirOption(QStringLiteral("autosave-dir"),
                                         QStringLiteral("Directory for --autosave. Defaults to local Pictures/Screenshots."),
                                         QStringLiteral("path"));
    QCommandLineOption autosaveTemplateOption(QStringLiteral("autosave-template"),
                                              QStringLiteral("Filename template for --autosave. Supports {datetime}, {date}, {time}, {target}, {app}, and {random}."),
                                              QStringLiteral("template"));
    QCommandLineOption printPathOption(QStringLiteral("print-path"),
                                       QStringLiteral("Print the saved file path for --file or --autosave."));
    QCommandLineOption noFreezeOption(QStringLiteral("no-freeze"),
                                       QStringLiteral("Select and capture the live desktop instead of the frozen frame."));
    QCommandLineOption includeCursorOption(QStringLiteral("include-cursor"),
                                           QStringLiteral("Include the mouse cursor in the screenshot."));
    QCommandLineOption includeDecorationOption(QStringList{
                                                   QStringLiteral("include-decoration"),
                                                   QStringLiteral("include-decorations"),
                                               },
                                               QStringLiteral("Include window decorations in window screenshots."));
    QCommandLineOption nativeResolutionOption(QStringLiteral("native-resolution"),
                                              QStringLiteral("Capture non-region targets in native output resolution when KWin supports it."));
    QCommandLineOption screenOption(QStringLiteral("screen"),
                                    QStringLiteral("Capture a named screen/output with the fullscreen target."),
                                    QStringLiteral("name"));
    QCommandLineOption interactiveOption(QStringLiteral("interactive"),
                                         QStringLiteral("Use KWin's interactive picker for supported targets."));
    QCommandLineOption delayOption(QStringLiteral("delay-ms"),
                                   QStringLiteral("Delay after selector closes before capture."),
                                   QStringLiteral("ms"));
    QCommandLineOption borderColorOption(QStringLiteral("border-color"),
                                         QStringLiteral("Selection border color, for example '#3daee9' or 'red'."),
                                         QStringLiteral("color"));
    QCommandLineOption debugOption(QStringLiteral("debug"), QStringLiteral("Print debug information."));

    parser.addOption(fileOption);
    parser.addOption(stdoutOption);
    parser.addOption(clipboardOption);
    parser.addOption(autosaveOption);
    parser.addOption(autosaveDirOption);
    parser.addOption(autosaveTemplateOption);
    parser.addOption(printPathOption);
    parser.addOption(noFreezeOption);
    parser.addOption(includeCursorOption);
    parser.addOption(includeDecorationOption);
    parser.addOption(nativeResolutionOption);
    parser.addOption(screenOption);
    parser.addOption(interactiveOption);
    parser.addOption(delayOption);
    parser.addOption(borderColorOption);
    parser.addOption(debugOption);
    parser.addPositionalArgument(QStringLiteral("target"), QStringLiteral("region, active-window, fullscreen, or workspace."));
    parser.process(app);

    Config config;
    config.autosaveDir = localScreenshotDir();
    const QJsonObject obj = readSettings();
    {
        config.autosaveDir = obj.value(QStringLiteral("save_directory")).toString(config.autosaveDir);
        const QString filename = obj.value(QStringLiteral("filename_template")).toString(config.autosaveTemplate);
        config.autosaveDir = QDir(expandHomePath(config.autosaveDir)).absolutePath();
        if (!filename.isEmpty() && !filename.contains(QChar('/')) && !filename.contains(QChar('\\')))
            config.autosaveTemplate = filename;
        const QString folder = obj.value(QStringLiteral("folder_template")).toString(QStringLiteral("YYYY-MM"));
        if (folder.isEmpty())
            config.folderTemplate.clear();
        else if (folder == QStringLiteral("YYYY-MM"))
            config.folderTemplate = QStringLiteral("yyyy-MM");
        config.randomLength = qBound(1, obj.value(QStringLiteral("random_length")).toInt(10), 64);
    }
    config.captureSound = obj.value(QStringLiteral("capture_sound")).toBool(true);
    config.soundVolume = qBound(0, obj.value(QStringLiteral("sound_volume")).toInt(50), 100);
    config.soundStyle = obj.value(QStringLiteral("sound_style")).toString(QStringLiteral("soft"));
    config.soundFile = obj.value(QStringLiteral("sound_file")).toString();
    config.notifications = obj.value(QStringLiteral("notifications")).toBool(true);
    config.secondaryDir = expandHomePath(obj.value(QStringLiteral("secondary_directory")).toString());
    config.secondaryMount = expandHomePath(obj.value(QStringLiteral("secondary_mount")).toString());
    if (!QDir::isAbsolutePath(config.secondaryDir)) config.secondaryDir.clear();
    if (!config.secondaryMount.isEmpty() && (!QDir::isAbsolutePath(config.secondaryMount) ||
        !(config.secondaryDir == config.secondaryMount || config.secondaryDir.startsWith(config.secondaryMount + QStringLiteral("/")))))
        config.secondaryDir.clear();
    config.retryCopies = obj.value(QStringLiteral("retry_copies")).toBool(true);
    config.imageFormat = obj.value(QStringLiteral("image_format")).toString(QStringLiteral("png"));
    if (config.imageFormat != QStringLiteral("jpeg") && config.imageFormat != QStringLiteral("webp"))
        config.imageFormat = QStringLiteral("png");
    config.imageQuality = qBound(1, obj.value(QStringLiteral("image_quality")).toInt(90), 100);
    config.pngCompression = qBound(0, obj.value(QStringLiteral("png_compression")).toInt(6), 9);
    config.ocrLanguage = obj.value(QStringLiteral("ocr_language")).toString(QStringLiteral("eng"));
    config.borderColor = defaultBorderColor(app);
    config.freeze = obj.value(QStringLiteral("freeze_screen")).toBool(true) && !parser.isSet(noFreezeOption);
    config.includeCursor = obj.value(QStringLiteral("include_cursor")).toBool(false) || parser.isSet(includeCursorOption);
    config.delayMs = qBound(0, obj.value(QStringLiteral("delay_ms")).toInt(40), 10000);
    const QColor savedColor(obj.value(QStringLiteral("border_color")).toString());
    if (savedColor.isValid()) config.borderColor = savedColor;
    config.includeDecoration = parser.isSet(includeDecorationOption);
    config.nativeResolution = parser.isSet(nativeResolutionOption);
    config.screenName = parser.value(screenOption);
    config.interactive = parser.isSet(interactiveOption);
    config.printPath = parser.isSet(printPathOption);
    config.debug = parser.isSet(debugOption) || qEnvironmentVariableIsSet("KWINSHOT_DEBUG") || obj.value(QStringLiteral("debug_logging")).toBool(false);

    if (parser.isSet(autosaveDirOption)) {
        if (parser.value(autosaveDirOption).isEmpty()) {
            parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                      QStringLiteral("--autosave-dir requires a path."),
                                      1);
        }
        config.autosaveDir = QDir(expandHomePath(parser.value(autosaveDirOption))).absolutePath();
        config.secondaryDir.clear();
    }

    if (parser.isSet(autosaveTemplateOption)) {
        const QString value = parser.value(autosaveTemplateOption);
        if (value.isEmpty()) {
            parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                      QStringLiteral("--autosave-template requires a value."),
                                      1);
        }
        if (value.contains(QLatin1Char('/'))) {
            parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                      QStringLiteral("--autosave-template must be a filename, not a path."),
                                      1);
        }
        config.autosaveTemplate = value;
    }

    if (parser.isSet(borderColorOption)) {
        const QColor color(parser.value(borderColorOption));
        if (!color.isValid()) {
            parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                      QStringLiteral("Invalid --border-color value: %1").arg(parser.value(borderColorOption)),
                                      1);
        }
        config.borderColor = color;
    }

    if (parser.isSet(delayOption)) {
        bool ok = false;
        const int value = parser.value(delayOption).toInt(&ok);
        if (!ok || value < 0) {
            parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                      QStringLiteral("Invalid --delay-ms value: %1").arg(parser.value(delayOption)),
                                      1);
        }
        config.delayMs = value;
    }

    const QStringList positional = parser.positionalArguments();
    const QString target = positional.isEmpty() ? (parser.isSet(configuredOption) ? QStringLiteral("fullscreen") : QStringLiteral("region")) : positional.first();
    if (positional.size() > 1) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("Too many positional arguments."),
                                  1);
    }

    if (target == QStringLiteral("region")) {
        config.target = Target::Region;
    } else if (target == QStringLiteral("active-window")) {
        config.target = Target::ActiveWindow;
    } else if (target == QStringLiteral("fullscreen") || target == QStringLiteral("full-screen")) {
        config.target = Target::Fullscreen;
    } else if (target == QStringLiteral("workspace")) {
        config.target = Target::Workspace;
    } else {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("Unknown target: %1").arg(target),
                                  1);
    }

    config.ocr = parser.isSet(ocrOption);
    if (config.ocr && config.target != Target::Region)
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error, QStringLiteral("--ocr requires region capture."), 1);
    const bool implicitCapture = !parser.isSet(fileOption) && !parser.isSet(stdoutOption) && !parser.isSet(autosaveOption) && !parser.isSet(clipboardOption) && (config.target == Target::Region || config.target == Target::Fullscreen);
    const bool configuredCapture = parser.isSet(configuredOption) || implicitCapture;
    config.cursorMonitor = configuredCapture && config.target == Target::Fullscreen && config.screenName.isEmpty() && !config.interactive;

    if (config.interactive && config.target != Target::ActiveWindow && config.target != Target::Fullscreen) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--interactive is only supported with active-window and fullscreen."),
                                  1);
    }

    if (config.includeDecoration && config.target != Target::ActiveWindow) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--include-decoration is only supported with active-window."),
                                  1);
    }

    if (config.nativeResolution && config.target == Target::Region) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--native-resolution is not supported with region."),
                                  1);
    }

    if (!config.screenName.isEmpty() && config.target != Target::Fullscreen) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--screen is only supported with fullscreen."),
                                  1);
    }

    if (parser.isSet(screenOption) && config.screenName.isEmpty()) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--screen requires a name."),
                                  1);
    }

    if (!config.screenName.isEmpty() && config.interactive) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--screen cannot be combined with --interactive."),
                                  1);
    }

    const int fileOutputOptions = int(parser.isSet(fileOption)) + int(parser.isSet(autosaveOption));
    if (fileOutputOptions > 1) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("Choose only one file output option."),
                                  1);
    }

    const int outputOptions = int(parser.isSet(fileOption))
        + int(parser.isSet(stdoutOption))
        + int(parser.isSet(autosaveOption));
    if (outputOptions > 1) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("Choose only one output option."),
                                  1);
    }

    if (parser.isSet(stdoutOption) && parser.isSet(clipboardOption)) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--stdout cannot be combined with --clipboard."),
                                  1);
    }

    if ((parser.isSet(autosaveDirOption) || parser.isSet(autosaveTemplateOption)) && !parser.isSet(autosaveOption) && !parser.isSet(configuredOption)) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--autosave-dir and --autosave-template require --autosave."),
                                  1);
    }

    if (config.printPath && !parser.isSet(fileOption) && !parser.isSet(autosaveOption) && !parser.isSet(configuredOption)) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--print-path requires --file or --autosave."),
                                  1);
    }

    if (config.printPath && parser.isSet(stdoutOption)) {
        parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                  QStringLiteral("--print-path cannot be combined with --stdout."),
                                  1);
    }

    config.copyToClipboard = parser.isSet(clipboardOption);

    if (parser.isSet(fileOption)) {
        if (parser.value(fileOption).isEmpty()) {
            parser.showMessageAndExit(QCommandLineParser::MessageType::Error,
                                      QStringLiteral("--file requires a path."),
                                      1);
        }
        config.output = Output::File;
        config.chooseOutput = false;
        config.filePath = parser.value(fileOption);
    } else if (parser.isSet(stdoutOption)) {
        config.output = Output::Stdout;
        config.chooseOutput = false;
    } else if (parser.isSet(autosaveOption) || configuredCapture) {
        config.output = Output::Autosave;
        config.chooseOutput = false;
        if (configuredCapture)
            config.copyToClipboard = parser.isSet(clipboardOption) || obj.value(QStringLiteral("copy_to_clipboard")).toBool(true);
    } else if (parser.isSet(clipboardOption)) {
        config.output = Output::Clipboard;
        config.chooseOutput = false;
    } else {
        config.output = Output::Clipboard;
    }

    if (config.ocr) config.chooseOutput = false;
    return config;
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("kwinshot"));
    QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));
    QGuiApplication::setDesktopFileName(QStringLiteral("net.local.kwinshot"));

    if (app.arguments().size() == 2 && app.arguments().at(1) == QStringLiteral("--history"))
        return showHistory();
    if (app.arguments().size() == 2 && app.arguments().at(1) == QStringLiteral("--sync-pending"))
        return retryPendingCopies();
    if (app.arguments().size() == 4 && app.arguments().at(1) == QStringLiteral("--notify-saved"))
        return screenshotNotification(app.arguments().at(2), app.arguments().at(3));
    if (app.arguments().size() == 2 && app.arguments().at(1) == QStringLiteral("--tray"))
        return runTray(app);

    if (app.arguments().size() == 2 && app.arguments().at(1) == QStringLiteral("--settings"))
        return showSettings(app);

    Config config = parseConfig(app);

    QLockFile instanceLock(instanceLockPath());
    if (!instanceLock.tryLock(0)) {
        std::fprintf(stderr, "kwinshot: another instance is already running\n");
        return 1;
    }

    if (config.cursorMonitor) {
        config.screenName = monitorUnderCursor();
        if (config.screenName.isEmpty()) {
            std::fprintf(stderr, "kwinshot: could not determine the monitor under the cursor; check kdotool getmouselocation\n");
            QMessageBox::warning(nullptr, QStringLiteral("KWinShot"), QStringLiteral("Could not determine the monitor under the cursor. Run kdotool getmouselocation --shell in a terminal to diagnose."));
            return 1;
        }
    }

    if (config.output == Output::Autosave && config.autosaveTemplate.contains(QStringLiteral("{app}")))
        config.appName = focusedAppName();

    QImage image;
    if (config.target == Target::ActiveWindow) {
        if (config.interactive) {
            image = captureInteractive(0, config.includeCursor, config.includeDecoration, config.nativeResolution, config.debug);
        } else {
            image = captureActiveWindow(config.includeCursor, config.includeDecoration, config.nativeResolution, config.debug);
        }
    } else if (config.target == Target::Fullscreen) {
        if (config.interactive) {
            image = captureInteractive(1, config.includeCursor, false, config.nativeResolution, config.debug);
        } else if (!config.screenName.isEmpty()) {
            image = captureScreen(config.screenName, config.includeCursor, config.nativeResolution, config.debug);
        } else {
            image = captureActiveScreen(config.includeCursor, config.nativeResolution, config.debug);
        }
    } else if (config.target == Target::Workspace) {
        image = captureWorkspace(config.includeCursor, config.nativeResolution, config.debug);
    } else {
        const Selection selection = selectRegion(config.freeze,
                                                 config.borderColor,
                                                 config.chooseOutput,
                                                 config.includeCursor,
                                                 config.debug);
        if (selection.globalRect.isNull()) {
            return 0;
        }

        if (config.chooseOutput) {
            if (selection.action == SelectionAction::Save) {
                config.output = Output::SaveDialog;
            } else {
                config.output = Output::Clipboard;
            }
        }

        if (config.debug) {
            std::fprintf(stderr, "kwinshot: region x=%d y=%d width=%d height=%d\n",
                         selection.globalRect.x(),
                         selection.globalRect.y(),
                         selection.globalRect.width(),
                         selection.globalRect.height());
        }

        if (config.freeze) {
            image = cropFrozenSelection(selection);
        }

        if (image.isNull()) {
            QCoreApplication::processEvents();
            QThread::msleep(uint(config.delayMs));
            QCoreApplication::processEvents();
            image = captureArea(selection.globalRect, config.includeCursor, config.debug);
        }

        if (config.output == Output::SaveDialog) {
            if (image.isNull()) {
                return 1;
            }
            return saveImageWithDialog(image, config) ? 0 : 1;
        }
    }

    if (image.isNull()) {
        if (config.output == Output::Autosave)
            QMessageBox::warning(nullptr, QStringLiteral("KWinShot"), QStringLiteral("KWin did not return a screenshot. Run kwinshot region --capture --debug in a terminal to diagnose."));
        return 1;
    }

    if (config.ocr) return recognizeText(image, config) ? 0 : 1;

    if (!writeOutput(image, config)) {
        if (config.output == Output::Autosave)
            QMessageBox::warning(nullptr, QStringLiteral("KWinShot"), QStringLiteral("Could not save the screenshot or copy it to the clipboard. Check the save directory and run the capture with --debug in a terminal.\n\nSave directory: ") + config.autosaveDir);
        return 1;
    }
    return 0;
}
