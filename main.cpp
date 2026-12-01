#include "core/client_window.h"
#include "core/illegal_shutdown_detector.h"
#include <QApplication>
#include <QStyleFactory>
#include <QDebug>
#include <QProcess>
#include <QLocalServer>
#include <QLocalSocket>
#include <QFile>
#include <QDir>
#ifndef Q_OS_WIN
#include <unistd.h>   // getuid()：单实例服务名按用户隔离，避免多用户互相占用
#endif

// [2026-11-20 麒麟2609 开机自启修复] 单实例服务名。
// 旧版 main.cpp 直接 ClientWindow window; window.show()，没有单实例保护：
// 开机自启的实例窗口未被桌面显示时，用户从桌面图标再点一次会新建第二个进程
// 和窗口（任务栏出现两个图标）。这里让第二个实例只发 SHOW 请求后立即退出，
// 由第一个实例把已有窗口拉回桌面并激活。
static QString elskyInstanceServerName()
{
    QString n = QStringLiteral("elsky-test-client-instance");
#ifdef Q_OS_WIN
    n += QStringLiteral("-win");
#else
    n += QString("-%1").arg(static_cast<long>(getuid()));
#endif
    return n;
}

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);

    qDebug() << "应用程序启动...";

    // 设置应用程序属性
    app.setApplicationName("ELSKYTestClient");
    app.setApplicationVersion("2.1");   // 与 deb 包 PK_VERSION 统一（原 1.5 落后于实际版本）
    app.setOrganizationName("ELSKY");

    // 设置样式
    app.setStyle(QStyleFactory::create("Fusion"));

    // ========== 退出路径兜底清理 ==========
    // 注册 aboutToQuit 信号处理，确保在事件循环正常退出时清理运行标志：
    // 1. 正常关闭窗口（closeEvent 触发后事件循环退出）
    // 2. 调用 app.quit() 主动退出
    // 注：SIGTERM/SIGINT 场景（统信DDE等桌面环境关机时直接发信号杀进程）
    // 已由 IllegalShutdownDetector 构造时安装的Unix信号处理器覆盖
    // （信号处理器内直接unlink标志文件，async-signal-safe，不依赖Qt事件循环）
    QObject::connect(&app, &QCoreApplication::aboutToQuit, []() {
        qDebug() << "[MAIN] 应用程序即将退出，清理运行标志文件";
        IllegalShutdownDetector::markCleanShutdown();
        // 同步文件系统缓冲区，确保删除操作真正写入磁盘
        QProcess::execute("sync");
    });
    // ================================

    // ========== 单实例：开机自启 + 桌面图标点击不再产生两个窗口 ==========
    // 麒麟 2609 现场：自启实例窗口未被桌面显示、任务栏点击无效；再点桌面图标
    // 时旧版新建第二个进程/窗口。这里用 QLocalServer 做进程间通知：第二个实例
    // 只发 "SHOW" 后立即退出，第一个实例执行 restoreAndActivate() 把已有窗口
    // 拉回当前桌面并激活。任一步失败都静默降级为旧行为，不阻断启动，
    // 不影响麒麟2503 / 统信1070 / Ubuntu / 龙芯等其他系统。
    const QString serverName = elskyInstanceServerName();
    QLocalServer instanceServer;
    {
        QLocalSocket probe;
        probe.connectToServer(serverName, QIODevice::WriteOnly);
        if (probe.waitForConnected(500)) {
            probe.write("SHOW\n");
            probe.flush();
            probe.waitForBytesWritten(200);
            probe.disconnectFromServer();
            qDebug() << "[MAIN] 已有实例在运行，已请求其显示主窗口，本次启动退出";
            return 0;
        }
        // 上次异常退出可能留下失效 socket；removeServer 只清理 socket 文件
        QLocalServer::removeServer(serverName);
    }
#if QT_VERSION >= QT_VERSION_CHECK(5, 6, 0)
    instanceServer.setSocketOptions(QLocalServer::UserAccessOption);
#endif
    if (!instanceServer.listen(serverName)) {
        qWarning() << "[MAIN] 单实例监听失败，降级为兼容模式:" << instanceServer.errorString();
    }

    qDebug() << "创建主窗口...";
    ClientWindow window;

    QObject::connect(&instanceServer, &QLocalServer::newConnection,
                     [&window, &instanceServer]() {
        while (instanceServer.hasPendingConnections()) {
            QLocalSocket *c = instanceServer.nextPendingConnection();
            if (c) {
                c->readAll();
                c->deleteLater();
            }
        }
        // 关键：不是再开一个窗口，而是把已有窗口恢复到当前桌面
        window.restoreAndActivate();
    });

    qDebug() << "显示主窗口...";
    window.show();

    qDebug() << "进入事件循环...";
    return app.exec();
}
