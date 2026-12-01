#ifndef NIC_BURN_MANAGER_H
#define NIC_BURN_MANAGER_H

// ============================================================================
// 网卡 MAC / 网口灯 刷写后端（基础测试 → "网卡MAC刷写"）
// [2026-11-28] 新增
//
// 支持芯片（按现场文档）：
//   1) RTL8111H（Realtek，PCI 10ec:8168）
//      工具：Realtek linuxpg 包（rtnicpg-* 用户态程序 + pgdrv.ko 内核驱动）
//      - rtnicpg-* 官方已提供 x86_64 / i686 / aarch64 / armv8(32位) / mipsel / mips64el
//        静态可执行文件 → 无需编译，按 uname -m 自动选择
//      - pgdrv.ko 与内核版本强相关 → 在目标机上用本机内核头编译一次，
//        按 "<架构>-<内核版本>" 缓存，后续直接复用
//      - eFuse 同样是有限次写入（工具输出 Efuse Write Count / Efuse Remain）
//   2) YT6801（Motorcomm 裕太，PCI 1f0a:6801）
//      工具：Motorcomm_NIC_Burn_Helper（厂商源码 v1.0.1.3）+ yt6801.cfg
//      - 源码随安装包放在 <app>/nic_burn/yt_nic_burn_helper/（顶层 Makefile +
//        YTComponent/ + YTNicBurnHelper/），工具依赖 pciutils 静态库，与架构强相关，
//        首次使用时在本机按架构自动 make 一次并缓存（<cache>/<arch>/...），之后直接复用
//      - 若该目录下已直接放置编译好的 Motorcomm_NIC_Burn_Helper，则无需编译
//      - 工具默认经 yt6801 驱动 ioctl 访问硬件，失败则回退 /dev/mem；只需 root，
//        不需要解绑驱动（与 RTL8111H 不同）
//      - MAC：-mac <addr> -index N（不带地址为查询）
//      - LED：-ledsim yt6801.cfg -index N 试刷 → 人工观察 → -ledapp -confirm -index N 正式写入
//      - LED 配置每个芯片最多只能正式写入 2 次（本模块本地记账 + 强提示）
//
// 设计要点（对应需求）：
//   ① 先检测网卡（PCI sysfs 枚举），没有可刷写芯片则禁止刷写
//   ② 按 PCI 厂商/设备 ID 识别芯片型号，仅开放有文档的型号，其余列表展示为"不支持"
//   ③ 架构/系统自动检测（uname -m / uname -r / os-release），不再让用户手选，
//      避免选错架构；驱动按内核自动编译并缓存
//   ④ 芯片选择由对话框完成（多种芯片时弹选择框）
//   ⑤ 同芯片多网卡 → 每个网卡一行输入框，按总线序号 1..N
//   ⑥ YT6801 LED：试刷 → 用户确认灯态 → 二次强确认 → 正式写入
//   ⑦ 写后回读校验一致才提示"刷写 MAC 成功"
// ============================================================================

#include <QObject>
#include <QString>
#include <QStringList>
#include <QList>
#include <QProcess>
#include <QTimer>
#include <functional>

class NicBurnManager : public QObject
{
    Q_OBJECT
public:
    enum ChipType {
        ChipUnknown = 0,
        ChipRealtek8111H,   // RTL8111H（PCI 10ec:8168）
        ChipYT6801          // YT6801（PCI 1f0a:6801）
    };

    struct NicInfo {
        QString pciAddr;          // "0000:01:00.0"
        int bus = 0;
        int dev = 0;
        int func = 0;
        quint16 vendor = 0;
        quint16 device = 0;
        QString netIf;            // eth0 / enp1s0，可能为空
        QString sysMac;           // 系统当前使用的 MAC（/sys/class/net/<if>/address）
        QString driver;           // 当前绑定驱动名（r8169 / yt6801 ...）
        ChipType chip = ChipUnknown;
        int toolIndex = -1;       // 厂商工具内的序号（Realtek: 1 起；YT6801: 0 起）
        bool isDefaultRouteIf = false;  // 该网口是否承载当前默认路由（刷写会断网）

        bool isBurnSupported() const { return chip != ChipUnknown; }
        QString chipName() const;
        QString displayName() const;   // "网卡 1  RTL8111H  0000:01:00.0  eth0"
    };

    struct YtDeviceInfo {              // -listdev 每一行
        int index = -1;
        QString pciAddr;               // "0000:0a:00.0"（新版有，旧版为空）
        QString nicName;
        QString driver;
        bool available = true;         // false → "(not available)"：接口不可用，不可刷写
        bool enabled = true;           // false → "(not enabled)"：网口未启用
        QString raw;
    };

    struct RealtekReadResult {
        bool ok = false;
        QString chipModel;        // "RTL8168H"
        QString mac;              // "C0:FB:F9:CE:00:02"，全 FF 返回空
        bool blank = false;       // 全 FF（未烧录）
        int writeCount = -1;      // Efuse Write Count
        int remainBytes = -1;     // Efuse Remain N Bytes
        QString raw;
    };

    explicit NicBurnManager(QObject *parent = nullptr);
    ~NicBurnManager() override;

    // ---- 环境 ----
    static QString arch();                 // uname -m
    static QString kernelRelease();        // uname -r
    static QString osPrettyName();         // /etc/os-release PRETTY_NAME
    static QString rtnicpgForArch(const QString &arch);   // 返回文件名，不支持返回空
    static QString archSupportMessage(const QString &arch);

    void setToolRoot(const QString &dir);  // 默认 <app>/nic_burn，测试可覆盖
    QString toolRoot() const;
    QString realtekSrcDir() const;         // <toolRoot>/linuxpg
    QString ytHelperDir() const;           // <toolRoot>/yt_nic_burn_helper（源码/预编译）
    QString cacheBase() const;             // 缓存根目录
    QString ytWorkDir() const;             // <cache>/<arch>/yt_nic_burn_helper（编译产物）
    QString ytHelperPath() const;          // 优先缓存产物，其次安装目录预编译文件
    QString ytCfgPath() const;             // 与工具同目录的 yt6801.cfg
    QString realtekWorkDir() const;        // 缓存工作目录（可写）
    QString pgdrvKoPath() const;           // 缓存工作目录下 pgdrv.ko

    bool realtekToolAvailable(QString *why) const;   // 架构是否支持 + 文件是否齐全
    bool ytToolAvailable(QString *why) const;
    bool kernelBuildAvailable(QString *why) const;   // /lib/modules/$(uname -r)/build 是否存在
    bool pgdrvLoaded() const { return m_pgdrvLoaded; }
    bool realtekDevicesUnbound() const { return m_unboundAddrs.size() > 0; }

    // ---- 检测 ----
    // sysfs 根目录：默认 /sys，测试时可用环境变量 ELSKY_NICBURN_SYSFS 覆盖
    static QString sysfsRoot();
    static QList<NicInfo> detectPciNics();
    static QString defaultRouteIf();        // 承载默认路由的网口名
    static QString chipTypeToString(ChipType t);

    // ---- 解析（纯函数，便于单元测试） ----
    static bool parseRealtekRead(const QString &out, RealtekReadResult *r);
    static bool parseRealtekWrite(const QString &out, const QString &expectMac);
    static QList<int> parseYtListDev(const QString &out, QList<QPair<int,int>> *busDev,
                                     QList<int> *func);
    // 兼容新版 "[Index:0] eth0 (pci 0000:0a:00.0) (driver 1.0.29)" 与
    // 旧版 "[Index:0]  (Bus 10, device 0, function 0)" 两种 -listdev 输出
    static QList<YtDeviceInfo> parseYtListDevInfo(const QString &out);
    static QString pciAddrFromBusDevFunc(int bus, int dev, int func);
    static QString parseYtCurrentMac(const QString &out);
    static bool parseYtOk(const QString &out);

    // ---- MAC 校验 ----
    static bool isValidUnicastMac(const QString &mac);
    static QString normalizeMac(const QString &mac);     // 统一为大写冒号分隔
    static QString macBytesSpaced(const QString &mac);   // "C0 FB F9 CE 00 02"
    static bool incrementMac(QString *mac);              // 末字节 +1（带进位）
    static bool isBlankMac(const QString &mac);          // 全 00 / 全 FF

    // ---- 运行外部命令（异步，GUI 不阻塞） ----
    // 以当前用户权限运行。done(ok, combinedOutput)
    void runAsUser(const QString &workDir, const QStringList &args, int timeoutMs,
                   std::function<void(bool, QString)> done);
    // 以管理员权限运行一段 shell 脚本（PrivilegeHelper::startPrivileged，必要时弹一次密码框）
    void runAsRoot(const QString &scriptBody, int timeoutMs,
                   std::function<void(bool, QString)> done);
    bool busy() const { return m_busy; }

    // ---- Realtek 驱动会话 ----
    // 编译（若需要）+ 解绑 r8169 + insmod pgdrv.ko。realtekAddrs 为要刷写的 Realtek 网卡 PCI 地址。
    void ensureRealtekDriver(const QStringList &realtekAddrs,
                             std::function<void(bool, QString)> done);
    // rmmod pgdrv + 重新绑回 r8169（对话框关闭时调用，尽力而为）
    void releaseRealtekDriver(std::function<void(bool, QString)> done = nullptr);

    // ---- Realtek 读写 ----
    void realtekRead(int nicNo, std::function<void(RealtekReadResult)> done);
    // 写入前先把 cfg 的 NODEID 改成目标 MAC（不依赖工具的自动 +1，避免串号）
    bool writeRealtekCfg(const QString &mac, QString *err);
    void realtekWrite(int nicNo, const QString &mac, std::function<void(bool, QString)> done);

    // ---- YT6801 ----
    // 确保工具可用：已有二进制直接用；否则用目录内源码（Makefile）在本机编译一次并缓存
    void ensureYtHelper(std::function<void(bool, QString)> done);
    void ytListDev(std::function<void(bool, QString)> done);
    void ytReadMac(int index, std::function<void(QString /*mac*/, QString /*raw*/)> done);
    void ytWriteMac(int index, const QString &mac, std::function<void(bool, QString)> done);
    void ytLedSim(int index, std::function<void(bool, QString)> done);
    void ytLedApply(int index, std::function<void(bool, QString)> done);

    // ---- LED 次数本地记账（按 PCI 地址） ----
    static int ledApplyCount(const QString &pciAddr);
    static void incLedApplyCount(const QString &pciAddr);

signals:
    void logMessage(const QString &msg);

private:
    enum PendingKind { PendingNone = 0, PendingUser, PendingRoot };

    void startProcess(QProcess *proc, const QString &workDir, const QString &program,
                      const QStringList &args, int timeoutMs,
                      std::function<void(bool, QString)> done, PendingKind kind);
    void compilePgdrv(std::function<void(bool, QString)> done);
    void compileYtHelper(std::function<void(bool, QString)> done);
    void loadPgdrv(const QStringList &realtekAddrs, std::function<void(bool, QString)> done);
    static QString findFileRecursive(const QString &dir, const QString &name);

    QString m_toolRoot;
    bool m_busy = false;
    bool m_pgdrvLoaded = false;
    QStringList m_unboundAddrs;
    QProcess *m_proc = nullptr;
    QTimer *m_timeout = nullptr;
    QByteArray m_outBuf;
    std::function<void(bool, QString)> m_doneCb;
    QString m_tempScript;
    PendingKind m_pending = PendingNone;
};

#endif // NIC_BURN_MANAGER_H
