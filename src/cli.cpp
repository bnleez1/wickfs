#include "cli.h"
#include "backend.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QSocketNotifier>
#include <QTimer>
#include <csignal>
#include <cstdio>
#include <sys/socket.h>
#include <unistd.h>

namespace {

int s_sigFd[2] = {-1, -1};

void handleDaemonSignal(int sig) {
    char b = (sig == SIGUSR1) ? 2 : 1;
    if (s_sigFd[0] >= 0) {
        const ssize_t ignored = ::write(s_sigFd[0], &b, sizeof(b));
        (void)ignored;
    }
}

void printErr(const QString &msg, bool json) {
    if (json) {
        QJsonObject o;
        o.insert("ok", false);
        o.insert("error", msg);
        std::fprintf(stderr, "%s\n", QJsonDocument(o).toJson(QJsonDocument::Compact).constData());
    } else {
        std::fprintf(stderr, "%s\n", msg.toUtf8().constData());
    }
}

void printOut(const QJsonObject &o) {
    std::fprintf(stdout, "%s\n", QJsonDocument(o).toJson(QJsonDocument::Indented).constData());
}

void printUsage() {
    std::fprintf(stdout,
        "wickfs — Smart on-demand Google Drive virtual filesystem & LFU/LRU cache manager\n\n"
        "Usage:\n"
        "  wickfs [open] [manifest.json|folder]                        Open the desktop app\n"
        "  wickfs check [--json]                                       Verify FUSE3, rclone, and cache readiness\n"
        "  wickfs status [--state-dir DIR] [--json]                    Show cache usage, disk budget, and file counts\n"
        "  wickfs ls [--filter all|frequent|pinned|cached|cloud] [--json]\n"
        "  wickfs access <path> [--state-dir DIR] [--json]             Hydrate file on-demand & record access\n"
        "  wickfs pin <path> [--state-dir DIR] [--json]                Pin file offline (never evicted)\n"
        "  wickfs unpin <path> [--state-dir DIR] [--json]              Return pinned file to smart cache\n"
        "  wickfs evict [<path>|--cold] [--state-dir DIR] [--json]     Evict a file or all cold cached files\n"
        "  wickfs budget [--max-mb N] [--min-free-gb N] [--threshold N] [--json]\n"
        "  wickfs sync [--remote NAME] [--folder DIR] [--json]         Sync catalog & enforce cache budget\n"
        "  wickfs auth [status|setup] [--client-id ID] [--client-secret S] [--import-json FILE] [--json]\n"
        "  wickfs daemon [--once] [--json]                             Run background sync & standby-wake daemon\n"
        "  wickfs autostart [enable|status] [--json]                   Configure auto-start on boot & wake from standby\n"
        "  wickfs plugin install [--json]                              Install the Omarchy top-bar sync widget (ben.wickfs)\n"
        "  wickfs skill install [--json]                               Install the wickfs agent skill\n"
        "  wickfs --help                                               Show this help\n");
}

int cmdAutostart(const QString &subcmd, bool json) {
    const QString home = QDir::homePath();
    const QString systemdUserDir = home + "/.config/systemd/user";
    const QString servicePath = systemdUserDir + "/wickfs.service";
    const QString defaultWantsDir = systemdUserDir + "/default.target.wants";
    const QString graphicalWantsDir = systemdUserDir + "/graphical-session.target.wants";
    const QString postBootHookDir = home + "/.config/omarchy/hooks/post-boot.d";
    const QString postBootHookPath = postBootHookDir + "/wickfs-sync";

    if (subcmd == "enable" || subcmd.isEmpty()) {
        QDir().mkpath(defaultWantsDir);
        QDir().mkpath(graphicalWantsDir);
        QDir().mkpath(postBootHookDir);

        // Remove legacy gdrive unit/hook files if migrating from the old name.
        QFile::remove(defaultWantsDir + "/gdrive.service");
        QFile::remove(graphicalWantsDir + "/gdrive.service");
        QFile::remove(systemdUserDir + "/gdrive.service");
        QFile::remove(postBootHookDir + "/gdrive-sync");

        const QString execBin = QFileInfo::exists("/usr/bin/wickfs")
            ? QStringLiteral("/usr/bin/wickfs")
            : (QFileInfo::exists(QCoreApplication::applicationFilePath())
                ? QCoreApplication::applicationFilePath()
                : QStringLiteral("%h/.local/bin/wickfs"));

        const QByteArray serviceContent =
            QStringLiteral(
                "[Unit]\n"
                "Description=WickFS Smart Cache FUSE3 Daemon & Standby Wake Sync\n"
                "After=network-online.target dbus.socket graphical-session.target\n"
                "Wants=network-online.target\n\n"
                "[Service]\n"
                "Type=simple\n"
                "ExecStart=%1 daemon\n"
                "Restart=always\n"
                "RestartSec=3\n\n"
                "[Install]\n"
                "WantedBy=default.target graphical-session.target\n")
            .arg(execBin)
            .toUtf8();

        QSaveFile svcOut(servicePath);
        if (svcOut.open(QIODevice::WriteOnly)) {
            svcOut.write(serviceContent);
            svcOut.commit();
        }

        QFile::remove(defaultWantsDir + "/wickfs.service");
        QFile::link(servicePath, defaultWantsDir + "/wickfs.service");
        QFile::remove(graphicalWantsDir + "/wickfs.service");
        QFile::link(servicePath, graphicalWantsDir + "/wickfs.service");

        const QByteArray hookContent =
            "#!/bin/bash\n"
            "# Ensure WickFS Smart Cache daemon is active and synced after boot\n"
            "systemctl --user start wickfs.service 2>/dev/null || wickfs sync >/dev/null 2>&1 || \"$HOME/.local/bin/wickfs\" sync >/dev/null 2>&1 &\n";

        QSaveFile hookOut(postBootHookPath);
        if (hookOut.open(QIODevice::WriteOnly)) {
            hookOut.write(hookContent);
            hookOut.commit();
            QFile::setPermissions(postBootHookPath,
                QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
                QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                QFileDevice::ReadOther | QFileDevice::ExeOther);
        }
    }

    const bool serviceExists = QFileInfo::exists(servicePath);
    const bool hookExists = QFileInfo::exists(postBootHookPath);

    if (json) {
        printOut({
            {"ok", serviceExists},
            {"autoStartOnBoot", serviceExists},
            {"wakeFromStandbySync", true},
            {"systemdService", servicePath},
            {"postBootHook", postBootHookPath},
            {"hookInstalled", hookExists}
        });
    } else {
        std::fprintf(stdout, "Auto-start on reboot:       %s (%s)\n",
                     serviceExists ? "enabled" : "disabled",
                     servicePath.toUtf8().constData());
        std::fprintf(stdout, "Wake from standby sync:     enabled (org.freedesktop.login1.Manager.PrepareForSleep)\n");
        std::fprintf(stdout, "Omarchy post-boot hook:     %s (%s)\n",
                     hookExists ? "installed" : "missing",
                     postBootHookPath.toUtf8().constData());
    }
    return serviceExists ? 0 : 1;
}

int cmdPluginInstall(bool json) {
    QString destDir;
    QString err;
    if (!Backend::installBarPlugin(true, &destDir, &err)) {
        printErr(err, json);
        return 1;
    }
    if (json) {
        printOut({{"ok", true}, {"pluginId", "ben.wickfs"}, {"path", destDir}});
    } else {
        std::fprintf(stdout, "Installed Omarchy bar widget plugin (ben.wickfs) to %s\n",
                     destDir.toUtf8().constData());
    }
    return 0;
}

int cmdSkillInstall(bool json) {
    QFile src(":/skill/SKILL.md");
    if (!src.open(QIODevice::ReadOnly)) {
        printErr("Bundled skill resource missing.", json);
        return 1;
    }
    const QByteArray data = src.readAll();
    const QString destDir = QDir::homePath() + "/.agents/skills/wickfs";
    QDir().mkpath(destDir);
    const QString destPath = destDir + "/SKILL.md";
    QSaveFile out(destPath);
    if (!out.open(QIODevice::WriteOnly) || out.write(data) != data.size() || !out.commit()) {
        printErr("Failed to write skill to " + destPath, json);
        return 1;
    }
    QDir(QDir::homePath() + "/.agents/skills/gdrive").removeRecursively();
    if (json) {
        printOut({{"ok", true}, {"path", destPath}});
    } else {
        std::fprintf(stdout, "Installed skill to %s\n", destPath.toUtf8().constData());
    }
    return 0;
}

QString extractOption(const QStringList &args, const QString &flag) {
    for (int i = 2; i < args.size(); ++i) {
        if (args.at(i) == flag && i + 1 < args.size())
            return args.at(i + 1);
    }
    return {};
}

QString extractPositional(const QStringList &args) {
    for (int i = 2; i < args.size(); ++i) {
        const QString a = args.at(i);
        if (a == "--state-dir" || a == "--filter" || a == "--max-mb"
            || a == "--min-free-gb" || a == "--threshold" || a == "--remote" || a == "--folder"
            || a == "--client-id" || a == "--client-secret" || a == "--import-json") {
            ++i;
            continue;
        }
        if (!a.startsWith('-'))
            return a;
    }
    return {};
}

} // namespace

bool isCliInvocation(const QStringList &args) {
    if (args.size() < 2)
        return false;
    const QString cmd = args.at(1);
    return cmd == "check" || cmd == "status" || cmd == "ls" || cmd == "access"
        || cmd == "pin" || cmd == "unpin" || cmd == "evict" || cmd == "budget"
        || cmd == "sync" || cmd == "auth" || cmd == "daemon" || cmd == "autostart"
        || cmd == "plugin" || cmd == "skill"
        || cmd == "--help" || cmd == "-h" || cmd == "--version" || cmd == "-v";
}

int runCli(int argc, char *argv[]) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qunsetenv("QT_QPA_PLATFORMTHEME");
    QGuiApplication app(argc, argv);
    app.setApplicationName("wickfs");
    app.setApplicationVersion("0.1.0");

    const QStringList args = app.arguments();
    const QString cmd = args.value(1);
    const bool json = args.contains("--json");

    if (cmd == "--help" || cmd == "-h") {
        printUsage();
        return 0;
    }
    if (cmd == "--version" || cmd == "-v") {
        std::fprintf(stdout, "wickfs 0.1.0\n");
        return 0;
    }
    if (cmd == "skill") {
        if (args.value(2) == "install")
            return cmdSkillInstall(json);
        printErr("Usage: wickfs skill install [--json]", json);
        return 1;
    }
    if (cmd == "plugin") {
        if (args.value(2) == "install")
            return cmdPluginInstall(json);
        printErr("Usage: wickfs plugin install [--json]", json);
        return 1;
    }
    if (cmd == "autostart") {
        const QString sub = extractPositional(args);
        return cmdAutostart(sub, json);
    }

    if (cmd != "daemon" || args.contains("--once"))
        qputenv("WICKFS_SYNC_BLOCKING", "1");

    const QString stateDir = extractOption(args, "--state-dir");
    if (cmd == "daemon" && stateDir.isEmpty() && !args.contains("--once")) {
        qputenv("WICKFS_ENABLE_FUSE", "1");
        qputenv("WICKFS_OWNER_FUSE", "1");
    }
    const QString mountDir = stateDir.isEmpty() ? QString() : (stateDir + "/mnt");
    Backend backend(stateDir, mountDir);

    if (cmd == "check") {
        const bool ok = backend.fuseAvailable();
        if (json) {
            QJsonObject o;
            o.insert("ok", ok);
            o.insert("fuseAvailable", backend.fuseAvailable());
            o.insert("rcloneAvailable", backend.rcloneAvailable());
            o.insert("sourceMode", backend.sourceMode());
            o.insert("remoteName", backend.remoteName());
            o.insert("mountPoint", backend.mountPoint());
            o.insert("status", backend.statusBannerText());
            printOut(o);
        } else {
            std::fprintf(stdout, "FUSE3 available: %s\n", backend.fuseAvailable() ? "yes" : "no");
            std::fprintf(stdout, "rclone available: %s\n", backend.rcloneAvailable() ? "yes" : "no");
            std::fprintf(stdout, "Mount point: %s\n", backend.mountPoint().toUtf8().constData());
            std::fprintf(stdout, "Status: %s\n", backend.statusBannerText().toUtf8().constData());
        }
        return ok ? 0 : 1;
    }

    if (cmd == "status") {
        QJsonObject o;
        o.insert("ok", true);
        o.insert("sourceMode", backend.sourceMode());
        o.insert("connection", backend.connectionSummary());
        o.insert("mountPoint", backend.mountPoint());
        o.insert("totalCloudBytes", static_cast<double>(backend.totalCloudBytes()));
        o.insert("cachedBytes", static_cast<double>(backend.cachedBytes()));
        o.insert("pinnedBytes", static_cast<double>(backend.pinnedBytes()));
        o.insert("hotCachedBytes", static_cast<double>(backend.hotCachedBytes()));
        o.insert("savedBytes", static_cast<double>(backend.savedBytes()));
        o.insert("maxCacheBytes", static_cast<double>(backend.maxCacheBytes()));
        o.insert("effectiveBudgetBytes", static_cast<double>(backend.effectiveBudgetBytes()));
        o.insert("diskAvailableBytes", static_cast<double>(backend.diskAvailableBytes()));
        o.insert("spaceSavedPercent", backend.spaceSavedPercent());
        o.insert("totalFiles", backend.totalFileCount());
        o.insert("frequentFiles", backend.frequentFileCount());
        o.insert("pinnedFiles", backend.pinnedFileCount());
        o.insert("cachedFiles", backend.cachedFileCount());
        o.insert("cloudOnlyFiles", backend.cloudOnlyFileCount());
        o.insert("syncing", backend.syncing());
        o.insert("syncState", backend.syncState());
        o.insert("syncStateLabel", backend.syncStateLabel());
        o.insert("syncDetailText", backend.syncDetailText());
        o.insert("activeSyncFile", backend.activeSyncFile());
        o.insert("syncProgress", backend.syncProgress());
        o.insert("lastSyncedFormatted", backend.lastSyncedFormatted());
        if (json) {
            printOut(o);
        } else {
            std::fprintf(stdout, "Sync status:  %s (%s)\n",
                         backend.syncStateLabel().toUtf8().constData(),
                         backend.syncDetailText().toUtf8().constData());
            std::fprintf(stdout, "Connection:   %s\n", backend.connectionSummary().toUtf8().constData());
            std::fprintf(stdout, "Mount point:  %s\n", backend.mountPoint().toUtf8().constData());
            std::fprintf(stdout, "Local cache:  %s / %s budget (%s pinned, %s hot)\n",
                         backend.cachedFormatted().toUtf8().constData(),
                         backend.effectiveBudgetFormatted().toUtf8().constData(),
                         backend.pinnedFormatted().toUtf8().constData(),
                         backend.hotCachedFormatted().toUtf8().constData());
            std::fprintf(stdout, "Cloud total:  %s (%d%% disk space saved: %s in cloud)\n",
                         backend.totalCloudFormatted().toUtf8().constData(),
                         backend.spaceSavedPercent(),
                         backend.savedFormatted().toUtf8().constData());
            std::fprintf(stdout, "Files:        %d total (%d frequent, %d pinned, %d cached, %d cloud-only)\n",
                         backend.totalFileCount(),
                         backend.frequentFileCount(),
                         backend.pinnedFileCount(),
                         backend.cachedFileCount(),
                         backend.cloudOnlyFileCount());
        }
        return 0;
    }

    if (cmd == "ls") {
        const QString filter = extractOption(args, "--filter");
        if (!filter.isEmpty())
            backend.setFilterMode(filter);

        QJsonArray arr;
        const auto &entries = backend.fileModel()->entries();
        for (const auto &e : entries) {
            QJsonObject item;
            item.insert("path", e.path);
            item.insert("name", e.name);
            item.insert("folder", e.folder);
            item.insert("category", e.category);
            item.insert("sizeBytes", static_cast<double>(e.sizeBytes));
            item.insert("sizeFormatted", Backend::formatSize(e.sizeBytes));
            item.insert("state", e.state);
            item.insert("pinned", e.pinned);
            item.insert("accessCount", e.accessCount);
            item.insert("hotScore", e.hotScore);
            item.insert("isFrequent", e.isFrequent);
            arr.append(item);
        }
        if (json) {
            printOut({{"ok", true}, {"count", arr.size()}, {"files", arr}});
        } else {
            for (const auto &e : entries) {
                std::fprintf(stdout, "%-8s  %-9s  %3dx  score:%5.1f  %s\n",
                             e.state.toUpper().toUtf8().constData(),
                             Backend::formatSize(e.sizeBytes).toUtf8().constData(),
                             e.accessCount,
                             e.hotScore,
                             e.path.toUtf8().constData());
            }
        }
        return 0;
    }

    if (cmd == "access") {
        const QString target = extractPositional(args);
        if (target.isEmpty()) {
            printErr("Usage: wickfs access <path> [--json]", json);
            return 1;
        }
        QString err;
        if (!backend.accessFile(target, &err)) {
            printErr(err, json);
            return 1;
        }
        const DriveFileEntry e = backend.entryForPath(target);
        if (json) {
            printOut({
                {"ok", true},
                {"path", e.path},
                {"state", e.state},
                {"accessCount", e.accessCount},
                {"hotScore", e.hotScore},
                {"isFrequent", e.isFrequent},
                {"cachedBytes", static_cast<double>(backend.cachedBytes())},
                {"localBlobPath", backend.localBlobPath(e.path)}
            });
        } else {
            std::fprintf(stdout, "Hydrated %s (accessCount=%d, hotScore=%.1f, state=%s)\n",
                         e.path.toUtf8().constData(), e.accessCount, e.hotScore, e.state.toUtf8().constData());
        }
        return 0;
    }

    if (cmd == "pin" || cmd == "unpin") {
        const QString target = extractPositional(args);
        if (target.isEmpty()) {
            printErr(QStringLiteral("Usage: wickfs %1 <path> [--json]").arg(cmd), json);
            return 1;
        }
        const bool pinVal = (cmd == "pin");
        if (!backend.setPinned(target, pinVal)) {
            printErr(QStringLiteral("File not found: %1").arg(target), json);
            return 1;
        }
        const DriveFileEntry e = backend.entryForPath(target);
        if (json) {
            printOut({
                {"ok", true},
                {"path", e.path},
                {"pinned", e.pinned},
                {"state", e.state},
                {"cachedBytes", static_cast<double>(backend.cachedBytes())}
            });
        } else {
            std::fprintf(stdout, "%s %s (state=%s)\n",
                         pinVal ? "Pinned" : "Unpinned",
                         e.path.toUtf8().constData(),
                         e.state.toUtf8().constData());
        }
        return 0;
    }

    if (cmd == "evict") {
        if (args.contains("--cold") || extractPositional(args).isEmpty()) {
            const int count = backend.evictColdFiles();
            if (json) {
                printOut({
                    {"ok", true},
                    {"evictedCount", count},
                    {"cachedBytes", static_cast<double>(backend.cachedBytes())},
                    {"savedBytes", static_cast<double>(backend.savedBytes())}
                });
            } else {
                std::fprintf(stdout, "Evicted %d cold cached file(s). Cached: %s\n",
                             count, backend.cachedFormatted().toUtf8().constData());
            }
            return 0;
        }
        const QString target = extractPositional(args);
        QString err;
        if (!backend.evictFile(target, &err)) {
            printErr(err, json);
            return 1;
        }
        if (json) {
            printOut({
                {"ok", true},
                {"path", target},
                {"cachedBytes", static_cast<double>(backend.cachedBytes())}
            });
        } else {
            std::fprintf(stdout, "Evicted %s to Cloud Only\n", target.toUtf8().constData());
        }
        return 0;
    }

    if (cmd == "budget") {
        const QString maxMbStr = extractOption(args, "--max-mb");
        const QString minFreeGbStr = extractOption(args, "--min-free-gb");
        const QString threshStr = extractOption(args, "--threshold");

        if (!maxMbStr.isEmpty())
            backend.setMaxCacheMb(maxMbStr.toInt());
        if (!minFreeGbStr.isEmpty())
            backend.setMinFreeDiskGb(minFreeGbStr.toInt());
        if (!threshStr.isEmpty())
            backend.setFrequentThreshold(threshStr.toInt());

        if (json) {
            printOut({
                {"ok", true},
                {"maxCacheMb", backend.maxCacheMb()},
                {"minFreeDiskGb", backend.minFreeDiskGb()},
                {"frequentThreshold", backend.frequentThreshold()},
                {"cachedBytes", static_cast<double>(backend.cachedBytes())},
                {"effectiveBudgetBytes", static_cast<double>(backend.effectiveBudgetBytes())}
            });
        } else {
            std::fprintf(stdout, "Max Cache: %d MB | Min Free Disk Floor: %d GB | Frequent Threshold: %dx | Currently Cached: %s\n",
                         backend.maxCacheMb(),
                         backend.minFreeDiskGb(),
                         backend.frequentThreshold(),
                         backend.cachedFormatted().toUtf8().constData());
        }
        return 0;
    }

    if (cmd == "sync") {
        const QString remote = extractOption(args, "--remote");
        const QString folder = extractOption(args, "--folder");
        if (!remote.isEmpty()) {
            if (!backend.connectRcloneRemote(remote)) {
                printErr(backend.statusBannerText(), json);
                return 1;
            }
        } else if (!folder.isEmpty()) {
            if (!backend.connectLocalSource(folder)) {
                printErr(backend.statusBannerText(), json);
                return 1;
            }
        } else {
            backend.syncNow();
        }
        if (json) {
            printOut({
                {"ok", true},
                {"sourceMode", backend.sourceMode()},
                {"totalFiles", backend.totalFileCount()},
                {"cachedBytes", static_cast<double>(backend.cachedBytes())}
            });
        } else {
            std::fprintf(stdout, "Synced %d files (%s cached)\n",
                         backend.totalFileCount(), backend.cachedFormatted().toUtf8().constData());
        }
        return 0;
    }

    if (cmd == "auth") {
        const QString sub = extractPositional(args);
        const QString remote = extractOption(args, "--remote").isEmpty()
            ? QStringLiteral("gdrive")
            : extractOption(args, "--remote");
        const QString importJson = extractOption(args, "--import-json");
        const QString clientId = extractOption(args, "--client-id");
        const QString clientSecret = extractOption(args, "--client-secret");

        if (sub == "setup" || !importJson.isEmpty() || !clientId.isEmpty() || args.contains("--builtin")) {
            if (!importJson.isEmpty()) {
                QString err;
                if (!backend.importGoogleClientSecretJson(importJson, remote, &err)) {
                    printErr(err, json);
                    return 1;
                }
            } else {
                if (!backend.configureOAuthClient(remote, clientId, clientSecret)) {
                    printErr(backend.statusBannerText(), json);
                    return 1;
                }
            }
        }

        if (json) {
            printOut({
                {"ok", true},
                {"remoteName", backend.remoteName()},
                {"sourceMode", backend.sourceMode()},
                {"rcloneConfigPath", backend.rcloneConfigPath()},
                {"oauthAuthorized", backend.oauthAuthorized()},
                {"oauthClientMode", backend.oauthClientModeLabel()},
                {"oauthClientIdConfigured", !backend.oauthClientId().isEmpty()},
                {"oauthStatusSummary", backend.oauthStatusSummary()}
            });
        } else {
            std::fprintf(stdout, "Google Drive Remote:  %s:\n", backend.remoteName().toUtf8().constData());
            std::fprintf(stdout, "OAuth Token Active:   %s\n", backend.oauthAuthorized() ? "yes" : "no");
            std::fprintf(stdout, "OAuth Client Mode:    %s\n", backend.oauthClientModeLabel().toUtf8().constData());
            std::fprintf(stdout, "Config File:          %s\n", backend.rcloneConfigPath().toUtf8().constData());
            std::fprintf(stdout, "Summary:              %s\n", backend.oauthStatusSummary().toUtf8().constData());
        }
        return 0;
    }

    if (cmd == "daemon") {
        if (!backend.mounted())
            backend.mountDrive();
        backend.syncNow();

        if (args.contains("--once")) {
            if (json) {
                printOut({
                    {"ok", true},
                    {"mode", "daemon-once"},
                    {"mounted", backend.mounted()},
                    {"mountPoint", backend.mountPoint()},
                    {"syncState", backend.syncState()},
                    {"totalFiles", backend.totalFileCount()},
                    {"cachedBytes", static_cast<double>(backend.cachedBytes())},
                    {"autoStartEnabled", backend.autoStartEnabled()}
                });
            } else {
                std::fprintf(stdout, "wickfs daemon initialized: mounted=%s, files=%d, state=%s\n",
                             backend.mounted() ? "yes" : "no",
                             backend.totalFileCount(),
                             backend.syncState().toUtf8().constData());
            }
            return 0;
        }

        // Watchdog: verify ~/Drive stays FUSE-mounted and auto-remount if lost
        QTimer mountWatchTimer;
        mountWatchTimer.setInterval(10 * 1000);
        QObject::connect(&mountWatchTimer, &QTimer::timeout, &backend, [&backend]() {
            if (!backend.mounted()) {
                std::fprintf(stderr, "wickfs daemon: mount missing at %s, remounting...\n",
                             backend.mountPoint().toUtf8().constData());
                std::fflush(stderr);
                backend.mountDrive();
            }
        });
        mountWatchTimer.start();

        // Periodic fallback root sync every 5 minutes (Drive changes poll runs every 30s)
        QTimer syncTimer;
        syncTimer.setInterval(5 * 60 * 1000);
        QObject::connect(&syncTimer, &QTimer::timeout, &backend, [&backend]() {
            if (!backend.mounted())
                backend.mountDrive();
            backend.syncNow();
        });
        syncTimer.start();

        // Fallback dbus-monitor watcher for PrepareForSleep in addition to QDBusConnection
        QProcess sleepMonitor;
        QObject::connect(&sleepMonitor, &QProcess::readyReadStandardOutput, &backend, [&sleepMonitor, &backend]() {
            while (sleepMonitor.canReadLine()) {
                const QString line = QString::fromUtf8(sleepMonitor.readLine());
                if (line.contains(QLatin1String("boolean true"))) {
                    backend.handleSystemWake(true);
                } else if (line.contains(QLatin1String("boolean false"))) {
                    QTimer::singleShot(1500, &backend, [&backend]() {
                        backend.handleSystemWake(false);
                    });
                }
            }
        });
        sleepMonitor.start(QStringLiteral("dbus-monitor"), {
            QStringLiteral("--system"),
            QStringLiteral("type='signal',sender='org.freedesktop.login1',interface='org.freedesktop.login1.Manager',member='PrepareForSleep'")
        });

        QSocketNotifier *sigNotifier = nullptr;
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, s_sigFd) == 0) {
            std::signal(SIGTERM, handleDaemonSignal);
            std::signal(SIGINT, handleDaemonSignal);
            std::signal(SIGUSR1, handleDaemonSignal);
            sigNotifier = new QSocketNotifier(s_sigFd[1], QSocketNotifier::Read, &app);
            QObject::connect(sigNotifier, &QSocketNotifier::activated, &app, [&app, &backend, sigNotifier]() {
                char tmp = 0;
                const ssize_t n = ::read(s_sigFd[1], &tmp, sizeof(tmp));
                if (n <= 0)
                    return;
                if (tmp == 2) {
                    if (!backend.mounted())
                        backend.mountDrive();
                    backend.pollRemoteChanges();
                    backend.refreshRecentDirs();
                    backend.syncNow();
                    return;
                }
                sigNotifier->setEnabled(false);
                app.quit();
            });
        }

        std::fprintf(stdout, "wickfs daemon running (mount=%s, standby-wake listener=active)\n",
                     backend.mountPoint().toUtf8().constData());
        std::fflush(stdout);
        return app.exec();
    }

    printErr("Unknown command: " + cmd, json);
    return 1;
}
