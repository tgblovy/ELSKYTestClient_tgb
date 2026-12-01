#include "nic_burn_manager.h"
#include "privilege_helper.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSettings>
#include <QSysInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>
#include <algorithm>

// ============================================================================
// 工具/缓存目录
// ============================================================================
static QString envOr(const char *name, const QString &fallback)
{
    const QByteArray v = qgetenv(name);
    return v.isEmpty() ? fallback : QString::fromLocal8Bit(v);
}

NicBurnManager::NicBurnManager(QObject *parent)
    : QObject(parent)
    , m_timeout(new QTimer(this))
{
    m_timeout->setSingleShot(true);
    connect(m_timeout, &QTimer::timeout, this, [this]() {
        if (m_proc && m_proc->state() == QProcess::Running) {
            m_proc->kill();
            m_proc->waitForFinished(2000);
        }
    });
}

NicBurnManager::~NicBurnManager()
{
    if (!m_tempScript.isEmpty())
        QFile::remove(m_tempScript);
}

// ---- 环境 ----
QString NicBurnManager::arch()
{
    // 以 `uname -m` 为准（x86_64 / aarch64 / mips64el / loongarch64 ...），与 Realtek 预编译包命名一致；
    // Qt5 的 QSysInfo 没有 kernelArchitecture()，currentCpuArchitecture() 在部分平台返回抽象名，故不用。
    QString a;
    QProcess un;
    un.start(QLatin1String("uname"), QStringList() << QLatin1String("-m"));
    if (un.waitForFinished(1000))
        a = QString::fromLocal8Bit(un.readAllStandardOutput()).trimmed().toLower();
    if (a.isEmpty())
        a = QSysInfo::currentCpuArchitecture().toLower();
    return envOr("ELSKY_NICBURN_ARCH", a);
}

QString NicBurnManager::kernelRelease()
{
    return envOr("ELSKY_NICBURN_KERNEL", QSysInfo::kernelVersion());
}

QString NicBurnManager::osPrettyName()
{
    QFile f(QLatin1String("/etc/os-release"));
    if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
        for (const QString &l : lines) {
            if (l.startsWith(QLatin1String("PRETTY_NAME="))) {
                QString v = l.mid(12).trimmed();
                if (v.startsWith(QLatin1Char('"')) && v.endsWith(QLatin1Char('"')))
                    v = v.mid(1, v.length() - 2);
                return v;
            }
        }
    }
    return QLatin1String("Linux");
}

QString NicBurnManager::rtnicpgForArch(const QString &arch)
{
    // Realtek 官方 linuxpg 包内自带的静态可执行文件（小端平台）
    static const struct { const char *match[4]; const char *bin; } table[] = {
        { {"x86_64", "amd64", nullptr, nullptr}, "rtnicpg-x86_64" },
        { {"i686", "i386", "i586", "x86"}, "rtnicpg-i686" },
        { {"aarch64", "arm64", nullptr, nullptr}, "rtnicpg-aarch64-armv8" },
        { {"armv7l", "armv6l", "armv8l", "arm"}, "rtnicpg-armv8" },
        { {"mips64el", "mipsel64", nullptr, nullptr}, "rtnicpg-mips64el-64r2" },
        { {"mipsel", "mips", nullptr, nullptr}, "rtnicpg-mipsel-32r2" },
    };
    for (const auto &row : table) {
        for (const char *m : row.match) {
            if (m && arch == QLatin1String(m))
                return QLatin1String(row.bin);
        }
    }
    return QString();
}

QString NicBurnManager::archSupportMessage(const QString &arch)
{
    if (rtnicpgForArch(arch).isEmpty()) {
        return QString("当前架构 %1 不在 Realtek 官方 linuxpg 预编译列表内"
                       "（x86_64/i686/aarch64/arm/mips），RTL8111H 无法刷写；YT6801 取决于厂商工具是否提供该架构版本。")
            .arg(arch);
    }
    return QString();
}

void NicBurnManager::setToolRoot(const QString &dir)
{
    m_toolRoot = dir;
}

QString NicBurnManager::toolRoot() const
{
    if (!m_toolRoot.isEmpty())
        return m_toolRoot;
    return envOr("ELSKY_NICBURN_TOOLROOT",
                 QCoreApplication::applicationDirPath() + "/nic_burn");
}

QString NicBurnManager::realtekSrcDir() const
{
    return toolRoot() + "/linuxpg";
}

QString NicBurnManager::ytHelperDir() const
{
    return toolRoot() + "/yt_nic_burn_helper";
}

QString NicBurnManager::cacheBase() const
{
    QString base = envOr("ELSKY_NICBURN_CACHE", QString());
    if (base.isEmpty()) {
        base = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
        if (base.isEmpty())
            base = QDir::homePath() + "/.cache";
        base += "/elsky-test-client/nic_burn";
    }
    return base;
}

QString NicBurnManager::ytWorkDir() const
{
    return cacheBase() + "/" + arch() + "/yt_nic_burn_helper";
}

QString NicBurnManager::ytHelperPath() const
{
    // 优先用本机编译的缓存产物；没有则用安装目录里已放置的预编译文件
    const QString cached = ytWorkDir() + "/Motorcomm_NIC_Burn_Helper";
    if (QFile::exists(cached))
        return cached;
    return ytHelperDir() + "/Motorcomm_NIC_Burn_Helper";
}

QString NicBurnManager::ytCfgPath() const
{
    // 文档命令是在工具目录下执行 "-ledsim yt6801.cfg"，cfg 必须与工具同目录
    const QString beside = QFileInfo(ytHelperPath()).path() + "/yt6801.cfg";
    if (QFile::exists(beside))
        return beside;
    return ytHelperDir() + "/yt6801.cfg";
}

QString NicBurnManager::findFileRecursive(const QString &dir, const QString &name)
{
    const QFileInfoList entries = QDir(dir).entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::NoSymLinks);
    for (const QFileInfo &fi : entries) {
        if (fi.isDir()) {
            if (fi.fileName() == QLatin1String(".git") || fi.fileName() == QLatin1String(".tmp_versions"))
                continue;
            const QString r = findFileRecursive(fi.absoluteFilePath(), name);
            if (!r.isEmpty())
                return r;
        } else if (fi.fileName() == name) {
            return fi.absoluteFilePath();
        }
    }
    return QString();
}

QString NicBurnManager::realtekWorkDir() const
{
    // 按"架构-内核"分目录：pgdrv.ko 与内核版本强绑定
    return cacheBase() + "/" + arch() + "-" + kernelRelease() + "/linuxpg";
}

QString NicBurnManager::pgdrvKoPath() const
{
    return realtekWorkDir() + "/pgdrv.ko";
}

static bool isBuildArtifact(const QString &name)
{
    // 预编译残留（针对别的内核编译的中间产物）一律不带，必须在本机重新编译
    // 注意：不能对带 nullptr 结尾的 C 数组做 range-for（会把 nullptr 也遍历进去，
    // QLatin1String(nullptr) 为空串，endsWith("") 对所有文件名都为真 → 所有文件被跳过）
    static const char *exts[] = { ".o", ".ko", ".mod.o", ".mod", ".cmd", ".mod.c", nullptr };
    for (int i = 0; exts[i]; ++i) {
        if (name.endsWith(QLatin1String(exts[i])))
            return true;
    }
    return name == QLatin1String("Module.symvers")
        || name == QLatin1String("modules.order")
        || name == QLatin1String(".tmp_versions");
}

static bool copyDirRecursive(const QString &src, const QString &dst, QString *err)
{
    if (!QDir().mkpath(dst)) {
        *err = "无法创建目录: " + dst;
        return false;
    }
    const QFileInfoList entries = QDir(src).entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::NoSymLinks);
    for (const QFileInfo &fi : entries) {
        const QString target = dst + "/" + fi.fileName();
        if (fi.isDir()) {
            if (fi.fileName() == QLatin1String(".git"))
                continue;
            if (!copyDirRecursive(fi.absoluteFilePath(), target, err))
                return false;
        } else {
            if (isBuildArtifact(fi.fileName()))
                continue;
            if (!QFile::exists(target) && !QFile::copy(fi.absoluteFilePath(), target)) {
                *err = "复制失败: " + fi.absoluteFilePath() + " → " + target;
                return false;
            }
            // QFile::copy 不保留权限位；rtnicpg-* 等必须可执行
            if (fi.isExecutable()) {
                QFile::setPermissions(target, QFile::permissions(target) | QFile::ExeOwner | QFile::ExeGroup | QFile::ExeOther);
            }
        }
    }
    return true;
}

bool NicBurnManager::realtekToolAvailable(QString *why) const
{
    if (rtnicpgForArch(arch()).isEmpty()) {
        *why = archSupportMessage(arch());
        return false;
    }
    const QString src = realtekSrcDir();
    if (!QFile::exists(src + "/" + rtnicpgForArch(arch()))) {
        *why = QString("缺少 Realtek 刷写工具: %1/%2").arg(src, rtnicpgForArch(arch()));
        return false;
    }
    if (!QFile::exists(src + "/pgdrv.c") || !QFile::exists(src + "/pgdrv.h")
        || !QFile::exists(src + "/Makefile")) {
        *why = QString("缺少 pgdrv 驱动源码: %1/pgdrv.c").arg(src);
        return false;
    }
    if (!QFile::exists(src + "/8168HEF.cfg")) {
        *why = QString("缺少配置模板: %1/8168HEF.cfg").arg(src);
        return false;
    }
    *why = QString();
    return true;
}

bool NicBurnManager::ytToolAvailable(QString *why) const
{
    const QString src = ytHelperDir();
    const bool hasBin = QFile::exists(src + "/Motorcomm_NIC_Burn_Helper")
                        || QFile::exists(ytWorkDir() + "/Motorcomm_NIC_Burn_Helper");
    const bool hasSource = QFile::exists(src + "/Makefile")
                           || !findFileRecursive(src, QLatin1String("Makefile")).isEmpty();
    if (!hasBin && !hasSource) {
        *why = QString("缺少 YT6801 刷写工具: %1\n"
                       "请把厂商 SDK（YTComponent）中的烧录工具源码或编译好的 "
                       "Motorcomm_NIC_Burn_Helper 放入该目录").arg(src);
        return false;
    }
    if (QFile::exists(ytCfgPath())) {
        *why = QString();
        return true;
    }
    // cfg 可能在源码树里，编译时一并复制
    if (hasSource && !findFileRecursive(src, QLatin1String("yt6801.cfg")).isEmpty()) {
        *why = QString();
        return true;
    }
    *why = QString("缺少 LED 配置文件: %1/yt6801.cfg").arg(src);
    return false;
}

bool NicBurnManager::kernelBuildAvailable(QString *why) const
{
    const QString build = "/lib/modules/" + kernelRelease() + "/build";
    if (!QFileInfo::exists(build)) {
        *why = QString("缺少内核头文件/构建目录 %1\n"
                       "请先安装（需要联网或本地软件源）：\n"
                       "  sudo apt-get install -y linux-headers-$(uname -r) build-essential")
                   .arg(build);
        return false;
    }
    *why = QString();
    return true;
}

// ============================================================================
// 检测
// ============================================================================
QString NicBurnManager::sysfsRoot()
{
    return envOr("ELSKY_NICBURN_SYSFS", "/sys");
}

static bool readHexFile(const QString &path, quint32 *val)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;
    bool ok = false;
    const QString s = QString::fromLatin1(f.readAll()).trimmed();
    *val = s.toULong(&ok, 16);
    return ok;
}

static QString readTextFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    return QString::fromLatin1(f.readAll()).trimmed();
}

QString NicBurnManager::defaultRouteIf()
{
    QFile f(sysfsRoot() == "/sys" ? "/proc/net/route" : sysfsRoot() + "/proc/net/route");
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    const QStringList lines = QString::fromLatin1(f.readAll()).split(QLatin1Char('\n'));
    for (int i = 1; i < lines.size(); ++i) {
        const QStringList cols = lines.at(i).simplified().split(QLatin1Char(' '));
        if (cols.size() > 1 && cols.at(1) == QLatin1String("00000000"))
            return cols.at(0);
    }
    return QString();
}

QList<NicBurnManager::NicInfo> NicBurnManager::detectPciNics()
{
    QList<NicInfo> result;
    const QString root = sysfsRoot();
    const QString devRoot = root + "/bus/pci/devices";
    const QDir dir(devRoot);
    if (!dir.exists())
        return result;

    const QString defIf = defaultRouteIf();
    const static QRegularExpression addrRe(
        QLatin1String("^[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\\.[0-7]$"));

    const QStringList entries = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &addr : entries) {
        if (!addrRe.match(addr).hasMatch())
            continue;
        const QString base = devRoot + "/" + addr;
        quint32 vendor = 0, device = 0, classCode = 0;
        if (!readHexFile(base + "/vendor", &vendor) || !readHexFile(base + "/device", &device))
            continue;
        if (!readHexFile(base + "/class", &classCode))
            continue;
        if ((classCode >> 16) != 0x02)   // 02xxxx = Network controller / Ethernet
            continue;

        NicInfo n;
        n.pciAddr = addr;
        const QStringList parts = addr.split(QChar::fromLatin1(':'));
        n.bus = parts.at(1).toInt(nullptr, 16);
        const QStringList df = parts.at(2).split(QChar::fromLatin1('.'));
        n.dev = df.at(0).toInt(nullptr, 16);
        n.func = df.at(1).toInt(nullptr, 16);
        n.vendor = quint16(vendor);
        n.device = quint16(device);

        const QStringList ifs = QDir(base + "/net").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        if (!ifs.isEmpty()) {
            n.netIf = ifs.first();
            n.sysMac = normalizeMac(readTextFile(root + "/class/net/" + n.netIf + "/address"));
        }
        const QString drvLink = QFile::symLinkTarget(base + "/driver");
        if (!drvLink.isEmpty())
            n.driver = QFileInfo(drvLink).fileName();
        n.isDefaultRouteIf = (!defIf.isEmpty() && defIf == n.netIf);

        if (n.vendor == 0x10ec && n.device == 0x8168)
            n.chip = ChipRealtek8111H;       // RTL8111H（8168 系列 MAC）
        else if (n.vendor == 0x1f0a && n.device == 0x6801)
            n.chip = ChipYT6801;             // Motorcomm YT6801
        else
            n.chip = ChipUnknown;

        result.append(n);
    }

    std::sort(result.begin(), result.end(), [](const NicInfo &a, const NicInfo &b) {
        if (a.bus != b.bus) return a.bus < b.bus;
        if (a.dev != b.dev) return a.dev < b.dev;
        return a.func < b.func;
    });
    return result;
}

QString NicBurnManager::chipTypeToString(ChipType t)
{
    switch (t) {
    case ChipRealtek8111H: return QStringLiteral("RTL8111H");
    case ChipYT6801:       return QStringLiteral("YT6801");
    default:               return QStringLiteral("未知");
    }
}

QString NicBurnManager::NicInfo::chipName() const
{
    if (chip != ChipUnknown)
        return chipTypeToString(chip);
    // 未开放型号：给出厂商名 + 设备 ID，方便后续按文档扩展
    QString vendorName;
    switch (vendor) {
    case 0x10ec: vendorName = "Realtek"; break;
    case 0x8086: vendorName = "Intel"; break;
    case 0x14e4: vendorName = "Broadcom"; break;
    case 0x1969: vendorName = "Qualcomm Atheros"; break;
    case 0x1f0a: vendorName = "Motorcomm"; break;
    default: break;
    }
    return QString("%1 %2:%3")
        .arg(vendorName.isEmpty() ? "其他网卡" : vendorName)
        .arg(vendor, 4, 16, QChar('0'))
        .arg(device, 4, 16, QChar('0'));
}

QString NicBurnManager::NicInfo::displayName() const
{
    QString s = QString("%1  %2").arg(chipName(), pciAddr);
    if (!netIf.isEmpty())
        s += "  " + netIf;
    return s;
}

// ============================================================================
// 解析
// ============================================================================
bool NicBurnManager::parseRealtekRead(const QString &out, RealtekReadResult *r)
{
    RealtekReadResult res;
    res.raw = out;
    if (out.contains(QLatin1String("No Support Card Found"), Qt::CaseInsensitive)) {
        *r = res;
        return false;
    }
    static const QRegularExpression modelRe(QLatin1String("This is (RTL\\w+)"));
    const auto m1 = modelRe.match(out);
    if (m1.hasMatch())
        res.chipModel = m1.captured(1);

    // 读操作输出 "NODEID = ..."，写操作输出 "NodeID = ..."，大小写不敏感
    static const QRegularExpression nodeRe(
        QLatin1String("NODEID\\s*=\\s*([0-9A-Fa-f]{2})\\s+([0-9A-Fa-f]{2})\\s+([0-9A-Fa-f]{2})\\s+"
                      "([0-9A-Fa-f]{2})\\s+([0-9A-Fa-f]{2})\\s+([0-9A-Fa-f]{2})"),
        QRegularExpression::CaseInsensitiveOption);
    const auto m2 = nodeRe.match(out);
    if (m2.hasMatch()) {
        QStringList bytes;
        for (int i = 1; i <= 6; ++i)
            bytes << m2.captured(i).toUpper();
        res.mac = bytes.join(QLatin1Char(':'));
    } else {
        *r = res;
        return false;   // 没读到 NODEID 视为失败（没有拿到有效内容）
    }
    static const QRegularExpression cntRe(QLatin1String("Efuse Write Count\\s*=\\s*(\\d+)"));
    const auto m3 = cntRe.match(out);
    if (m3.hasMatch())
        res.writeCount = m3.captured(1).toInt();
    static const QRegularExpression remRe(QLatin1String("Efuse Remain\\s+(\\d+)\\s+Bytes"));
    const auto m4 = remRe.match(out);
    if (m4.hasMatch())
        res.remainBytes = m4.captured(1).toInt();

    res.blank = isBlankMac(res.mac);
    if (res.blank)
        res.mac.clear();
    res.ok = true;
    *r = res;
    return true;
}

bool NicBurnManager::parseRealtekWrite(const QString &out, const QString &expectMac)
{
    // 工具退出码恒为 0，只能看输出。成功标志：PG Efuse is Successful!!! + 回显 NodeID 一致
    if (!out.contains(QRegularExpression(QLatin1String("Efuse is Successful"), QRegularExpression::CaseInsensitiveOption)))
        return false;
    RealtekReadResult r;
    if (!parseRealtekRead(out, &r))
        return false;
    return normalizeMac(r.mac) == normalizeMac(expectMac);
}

QList<int> NicBurnManager::parseYtListDev(const QString &out, QList<QPair<int, int>> *busDev,
                                          QList<int> *func)
{
    QList<int> indexes;
    // 形如： [Index:0]  (Bus 10, device 0, function 0)
    static const QRegularExpression re(
        QLatin1String("\\[\\s*Index\\s*:\\s*(\\d+)\\s*\\]\\s*\\(\\s*Bus\\s+(\\d+)\\s*,\\s*device\\s+(\\d+)\\s*,\\s*function\\s+(\\d+)\\s*\\)"),
        QRegularExpression::CaseInsensitiveOption);
    auto it = re.globalMatch(out);
    while (it.hasNext()) {
        const auto m = it.next();
        indexes << m.captured(1).toInt();
        if (busDev)
            *busDev << qMakePair(m.captured(2).toInt(), m.captured(3).toInt());
        if (func)
            *func << m.captured(4).toInt();
    }
    return indexes;
}

QString NicBurnManager::pciAddrFromBusDevFunc(int bus, int dev, int func)
{
    return QString("%1:%2:%3.%4")
        .arg(0, 4, 16, QChar('0'))
        .arg(bus, 2, 16, QChar('0'))
        .arg(dev, 2, 16, QChar('0'))
        .arg(func);
}

QList<NicBurnManager::YtDeviceInfo> NicBurnManager::parseYtListDevInfo(const QString &out)
{
    QList<YtDeviceInfo> result;
    // 新版：[Index:0] eth0 (pci 0000:0a:00.0) (driver 1.0.29) [(not available) | (not enabled)]
    static const QRegularExpression reNew(
        QLatin1String("\\[\\s*Index\\s*:\\s*(\\d+)\\s*\\]\\s*([^\\r\\n]*)"));
    // 旧版：[Index:0]  (Bus 10, device 0, function 0)
    static const QRegularExpression reOld(
        QLatin1String("\\[\\s*Index\\s*:\\s*(\\d+)\\s*\\]\\s*\\(\\s*Bus\\s+(\\d+)\\s*,\\s*device\\s+(\\d+)\\s*,\\s*function\\s+(\\d+)\\s*\\)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression rePci(
        QLatin1String("\\(\\s*pci\\s+([0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\\.[0-7])\\s*\\)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression reDrv(
        QLatin1String("\\(\\s*driver\\s+([^)]*)\\)"), QRegularExpression::CaseInsensitiveOption);

    auto it = reNew.globalMatch(out);
    while (it.hasNext()) {
        const auto m = it.next();
        YtDeviceInfo d;
        d.index = m.captured(1).toInt();
        d.raw = m.captured(0);
        QString rest = m.captured(2);
        const auto mp = rePci.match(rest);
        if (mp.hasMatch()) {
            d.pciAddr = mp.captured(1).toLower();
            rest.remove(mp.captured(0));
        }
        const auto md = reDrv.match(rest);
        if (md.hasMatch()) {
            d.driver = md.captured(1).trimmed();
            rest.remove(md.captured(0));
        }
        if (rest.contains(QLatin1String("(not available)"), Qt::CaseInsensitive))
            d.available = false;
        if (rest.contains(QLatin1String("(not enabled)"), Qt::CaseInsensitive))
            d.enabled = false;
        // 旧版行（只有 Bus/device/function，没有 pci 字段）：按 BDF 换算成 PCI 地址
        if (d.pciAddr.isEmpty()) {
            const auto mo = reOld.match(m.captured(0));
            if (mo.hasMatch()) {
                d.pciAddr = pciAddrFromBusDevFunc(mo.captured(2).toInt(), mo.captured(3).toInt(), mo.captured(4).toInt());
                rest.remove(QRegularExpression(QLatin1String("\\(\\s*Bus[^)]*\\)")));
            }
        }
        d.nicName = rest.trimmed();
        result << d;
    }
    if (!result.isEmpty())
        return result;

    auto io = reOld.globalMatch(out);
    while (io.hasNext()) {
        const auto m = io.next();
        YtDeviceInfo d;
        d.index = m.captured(1).toInt();
        d.raw = m.captured(0);
        d.pciAddr = pciAddrFromBusDevFunc(m.captured(2).toInt(), m.captured(3).toInt(), m.captured(4).toInt());
        result << d;
    }
    return result;
}

QString NicBurnManager::parseYtCurrentMac(const QString &out)
{
    static const QRegularExpression re(
        QLatin1String("Current MAC address\\s*:\\s*([0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5})"),
        QRegularExpression::CaseInsensitiveOption);
    const auto m = re.match(out);
    return m.hasMatch() ? normalizeMac(m.captured(1)) : QString();
}

bool NicBurnManager::parseYtOk(const QString &out)
{
    // 工具每次成功均输出 "Operation succeeded!"
    static const QRegularExpression okRe(QLatin1String("Operation succeeded"),
                                         QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression badRe(QLatin1String("\\b(fail|failed|error)\\b"),
                                          QRegularExpression::CaseInsensitiveOption);
    // 新版失败结尾为 "Operation failed=N!"，旧版为 "Operation failed!"；均不含 succeeded
    return out.contains(okRe) && !out.contains(badRe)
           && !out.contains(QLatin1String("Operation failed"));
}

// ============================================================================
// MAC 校验
// ============================================================================
QString NicBurnManager::normalizeMac(const QString &mac)
{
    QString s = mac.trimmed();
    s.remove(QRegularExpression(QLatin1String("[^0-9A-Fa-f]")));
    if (s.size() != 12)
        return mac.trimmed().toUpper();
    QString out;
    for (int i = 0; i < 12; i += 2) {
        if (i) out += QLatin1Char(':');
        out += s.mid(i, 2).toUpper();
    }
    return out;
}

QString NicBurnManager::macBytesSpaced(const QString &mac)
{
    return normalizeMac(mac).split(QLatin1Char(':')).join(QLatin1Char(' '));
}

bool NicBurnManager::isBlankMac(const QString &mac)
{
    const QString m = normalizeMac(mac);
    return m == "00:00:00:00:00:00" || m == "FF:FF:FF:FF:FF:FF";
}

bool NicBurnManager::isValidUnicastMac(const QString &mac)
{
    static const QRegularExpression re(
        QLatin1String("^([0-9A-F]{2}:){5}[0-9A-F]{2}$"));
    const QString m = normalizeMac(mac);
    if (!re.match(m).hasMatch())
        return false;
    if (isBlankMac(m))
        return false;
    bool ok = false;
    const int first = m.left(2).toInt(&ok, 16);
    if (!ok)
        return false;
    // bit0 = 1 → 组播/广播地址；bit1 = 1 → 本地管理地址（允许，仅提示）
    if (first & 0x01)
        return false;
    return true;
}

bool NicBurnManager::incrementMac(QString *mac)
{
    const QString m = normalizeMac(*mac);
    QStringList bytes = m.split(QLatin1Char(':'));
    if (bytes.size() != 6)
        return false;
    int carry = 1;
    for (int i = 5; i >= 0 && carry; --i) {
        bool ok = false;
        int v = bytes.at(i).toInt(&ok, 16) + carry;
        carry = (v > 0xFF) ? 1 : 0;
        bytes[i] = QString("%1").arg(v & 0xFF, 2, 16, QChar('0')).toUpper();
    }
    *mac = bytes.join(QLatin1Char(':'));
    return carry == 0;
}

// ============================================================================
// 进程执行
// ============================================================================
void NicBurnManager::startProcess(QProcess *proc, const QString &workDir, const QString &program,
                                  const QStringList &args, int timeoutMs,
                                  std::function<void(bool, QString)> done, PendingKind kind)
{
    m_busy = true;
    m_pending = kind;
    m_proc = proc;
    m_outBuf.clear();
    m_doneCb = std::move(done);

    proc->setProcessChannelMode(QProcess::MergedChannels);
    if (!workDir.isEmpty())
        proc->setWorkingDirectory(workDir);

    connect(proc, &QProcess::readyRead, this, [this, proc]() {
        m_outBuf += proc->readAll();
    });
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int exitCode, QProcess::ExitStatus status) {
                Q_UNUSED(status)
                const QString out = QString::fromLocal8Bit(m_outBuf);
                auto cb = m_doneCb;
                m_doneCb = nullptr;
                m_proc = nullptr;
                m_busy = false;
                m_pending = PendingNone;
                m_timeout->stop();
                if (!m_tempScript.isEmpty()) {
                    QFile::remove(m_tempScript);
                    m_tempScript.clear();
                }
                if (cb)
                    cb(exitCode == 0, out);
            });
    connect(proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (err == QProcess::FailedToStart) {
            auto cb = m_doneCb;
            m_doneCb = nullptr;
            m_proc = nullptr;
            m_busy = false;
            m_pending = PendingNone;
            m_timeout->stop();
            if (cb)
                cb(false, QString::fromLocal8Bit(m_outBuf) + "\n[无法启动进程]");
        }
        // 其他错误（Crash/Timeoutkill）会紧随 finished 信号，由 finished 统一收尾
    });

    m_timeout->start(timeoutMs);
    // root 场景下进程已由 PrivilegeHelper::startPrivileged 启动，program 为空，不可再次 start
    if (!program.isEmpty())
        proc->start(program, args);
}

void NicBurnManager::runAsUser(const QString &workDir, const QStringList &args, int timeoutMs,
                               std::function<void(bool, QString)> done)
{
    if (m_busy) {
        done(false, QStringLiteral("[上一个操作尚未结束]"));
        return;
    }
    if (args.isEmpty()) {
        done(false, QStringLiteral("[参数为空]"));
        return;
    }
    auto *proc = new QProcess(this);
    startProcess(proc, workDir, args.first(), args.mid(1), timeoutMs, std::move(done), PendingUser);
}

void NicBurnManager::runAsRoot(const QString &scriptBody, int timeoutMs,
                               std::function<void(bool, QString)> done)
{
    if (m_busy) {
        done(false, QStringLiteral("[上一个操作尚未结束]"));
        return;
    }
    // 写临时脚本（带 PID 防多实例互相覆盖），交统一权限模块以管理员身份执行
    m_tempScript = QString("/tmp/elsky_nic_burn_%1_%2.sh")
                       .arg(QCoreApplication::applicationPid())
                       .arg(QDateTime::currentMSecsSinceEpoch() % 100000);
    {
        QFile f(m_tempScript);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            m_tempScript.clear();
            done(false, "无法创建临时脚本: " + m_tempScript);
            return;
        }
        QTextStream out(&f);
        out << "#!/bin/bash\n"
            << "export LC_ALL=C\n"
            << scriptBody << "\n";
    }
    QFile::setPermissions(m_tempScript,
                          QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner |
                          QFile::ReadGroup | QFile::ExeGroup |
                          QFile::ReadOther | QFile::ExeOther);

    QString privErr;
    QProcess *proc = PrivilegeHelper::startPrivileged(QStringList() << m_tempScript, &privErr);
    if (!proc) {
        QFile::remove(m_tempScript);
        m_tempScript.clear();
        done(false, QStringLiteral("获取管理员权限失败: ") + privErr);
        return;
    }
    proc->setParent(this);
    startProcess(proc, QString(), QString(), QStringList(), timeoutMs, std::move(done), PendingRoot);
}

// ============================================================================
// Realtek 驱动会话
// ============================================================================
void NicBurnManager::compilePgdrv(std::function<void(bool, QString)> done)
{
    QString why;
    if (QFile::exists(pgdrvKoPath())) {
        // 已缓存：用 modinfo 校验 vermagic 是否与当前内核一致，不一致则删除重编
        QProcess mi;
        mi.start("modinfo", QStringList() << "-F" << "vermagic" << pgdrvKoPath());
        if (mi.waitForFinished(3000)) {
            const QString vm = QString::fromLocal8Bit(mi.readAllStandardOutput()).trimmed();
            if (vm.startsWith(kernelRelease())) {
                done(true, "已使用缓存的 pgdrv.ko（内核匹配）");
                return;
            }
            emit logMessage("缓存的 pgdrv.ko 与当前内核不匹配，重新编译...");
        } else {
            done(true, "已使用缓存的 pgdrv.ko");
            return;
        }
        QFile::remove(pgdrvKoPath());
    }
    if (!kernelBuildAvailable(&why)) {
        done(false, why);
        return;
    }
    const QString wd = realtekWorkDir();
    // 首次：把安装目录里的 linuxpg 复制到缓存工作目录（安装目录可能只读）
    if (!QFile::exists(wd + "/pgdrv.c")) {
        QString err;
        if (!copyDirRecursive(realtekSrcDir(), wd, &err)) {
            done(false, err);
            return;
        }
    }
    emit logMessage("首次在本机编译 pgdrv 驱动（约 10~60 秒），之后同一内核直接复用...");
    const QStringList args { "-C", "/lib/modules/" + kernelRelease() + "/build",
                             "M=" + wd, "modules" };
    runAsUser(wd, QStringList() << "make" << args, 300000, [this, wd, done](bool ok, QString out) {
        if (!ok || !QFile::exists(wd + "/pgdrv.ko")) {
            // 过滤出错误行，便于用户定位
            QStringList errs;
            for (const QString &l : out.split(QLatin1Char('\n')))
                if (l.contains(QLatin1String("error"), Qt::CaseInsensitive)
                    || l.contains(QLatin1String("No such file")))
                    errs << l.trimmed();
            done(false, "pgdrv.ko 编译失败：\n" + (errs.isEmpty() ? out.right(600) : errs.join("\n")));
            return;
        }
        done(true, "pgdrv.ko 编译成功");
    });
}

void NicBurnManager::loadPgdrv(const QStringList &realtekAddrs,
                               std::function<void(bool, QString)> done)
{
    // 顺序：先把目标网卡从系统驱动解绑 → 加载 pgdrv → 按（总线序）逐个绑定
    // pgdrv 的设备序号 = 绑定顺序，因此 /# N 与界面上"网卡 N"严格对应
    QStringList sorted = realtekAddrs;
    std::sort(sorted.begin(), sorted.end(), [](const QString &a, const QString &b) {
        return QString::compare(a, b, Qt::CaseInsensitive) < 0;
    });
    if (sorted.isEmpty()) {
        done(false, "没有需要刷写的 RTL8111H 网卡");
        return;
    }
    QString body;
    body += "cd '" + pgdrvKoPath().left(pgdrvKoPath().lastIndexOf('/')) + "' || exit 3\n";
    body += "if ! lsmod | grep -qw pgdrv; then\n"
            "  insmod '" + pgdrvKoPath() + "' || { echo '[insmod pgdrv.ko 失败]'; exit 4; }\n"
            "fi\n";
    body += "modprobe r8169 2>/dev/null; true\n";
    for (const QString &a : sorted) {
        const QString dev = "/sys/bus/pci/devices/" + a;
        body += QString(
            "a=%1\n"
            "cur=$(basename \"$(readlink -f %2/driver 2>/dev/null)\" 2>/dev/null)\n"
            "if [ -n \"$cur\" ] && [ \"$cur\" != \"pgdrv\" ]; then\n"
            "  echo -n \"$a\" > /sys/bus/pci/drivers/$cur/unbind || { echo \"[解绑 $cur 失败: $a]\"; exit 5; }\n"
            "  echo \"UNBOUND $a $cur\"\n"
            "fi\n"
            "if [ \"$(basename \"$(readlink -f %2/driver 2>/dev/null)\" 2>/dev/null)\" != \"pgdrv\" ]; then\n"
            "  echo -n \"$a\" > /sys/bus/pci/drivers/pgdrv/bind || { echo \"[绑定 pgdrv 失败: $a]\"; exit 6; }\n"
            "fi\n"
            "echo \"BOUND $a -> pgdrv\"\n").arg(a, dev);
    }
    body += "ls /dev/TAIWAN* 2>/dev/null || true\n";

    runAsRoot(body, 60000, [this, sorted, done](bool ok, QString out) {
        if (ok) {
            m_pgdrvLoaded = true;
            m_unboundAddrs = sorted;
        }
        done(ok, out);
    });
}

void NicBurnManager::ensureRealtekDriver(const QStringList &realtekAddrs,
                                         std::function<void(bool, QString)> done)
{
    compilePgdrv([this, realtekAddrs, done](bool ok, QString msg) {
        if (!ok) {
            done(false, msg);
            return;
        }
        emit logMessage(msg);
        loadPgdrv(realtekAddrs, [done](bool ok2, QString out) {
            done(ok2, out);
        });
    });
}

void NicBurnManager::releaseRealtekDriver(std::function<void(bool, QString)> done)
{
    if (!m_pgdrvLoaded) {
        if (done) done(true, QString());
        return;
    }
    QString body = "rmmod pgdrv 2>&1 || echo '[rmmod pgdrv 失败]'\n";
    for (const QString &a : m_unboundAddrs) {
        body += QString("echo -n '%1' > /sys/bus/pci/drivers/r8169/bind 2>/dev/null && echo \"REBOUND %1 -> r8169\" || true\n").arg(a);
    }
    runAsRoot(body, 30000, [this, done](bool ok, QString out) {
        m_pgdrvLoaded = false;
        m_unboundAddrs.clear();
        if (done) done(ok, out);
    });
}

// ============================================================================
// Realtek 读写
// ============================================================================
bool NicBurnManager::writeRealtekCfg(const QString &mac, QString *err)
{
    // 用安装目录里的原始模板生成工作副本，只改 NODEID 行；
    // 不依赖工具"写成功后 NODEID 自动+1"，避免多网卡时串号。
    const QString tmplPath = realtekSrcDir() + "/8168HEF.cfg";
    QFile tf(tmplPath);
    if (!tf.open(QIODevice::ReadOnly | QIODevice::Text)) {
        *err = "无法读取配置模板: " + tmplPath;
        return false;
    }
    QString cfg = QString::fromLatin1(tf.readAll());
    static const QRegularExpression nodeRe(QLatin1String("(?m)^[ \\t]*NODEID[ \\t]*=.*$"));
    if (!nodeRe.match(cfg).hasMatch()) {
        *err = "配置模板中没有 NODEID 行: " + tmplPath;
        return false;
    }
    cfg.replace(nodeRe, "NODEID = " + macBytesSpaced(mac));

    const QString wd = realtekWorkDir();
    if (!QDir().mkpath(wd)) {
        *err = "无法创建工作目录: " + wd;
        return false;
    }
    const QString dst = wd + "/8168HEF.cfg";
    QFile df(dst);
    if (!df.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
        *err = "无法写入配置文件: " + dst;
        return false;
    }
    df.write(cfg.toLatin1());
    return true;
}

void NicBurnManager::realtekRead(int nicNo, std::function<void(RealtekReadResult)> done)
{
    const QString bin = rtnicpgForArch(arch());
    const QString body = QString("cd '%1' || exit 3\nchmod +x '%2' 2>/dev/null; '%2' /efuse /r /# %3 </dev/null\n")
                             .arg(realtekWorkDir(), realtekWorkDir() + "/" + bin)
                             .arg(nicNo);
    runAsRoot(body, 60000, [done](bool ok, QString out) {
        RealtekReadResult r;
        const bool parsed = NicBurnManager::parseRealtekRead(out, &r);
        if (!parsed && r.raw.isEmpty())
            r.raw = out;
        Q_UNUSED(ok)
        done(r);
    });
}

void NicBurnManager::realtekWrite(int nicNo, const QString &mac,
                                  std::function<void(bool, QString)> done)
{
    QString err;
    if (!writeRealtekCfg(mac, &err)) {
        done(false, err);
        return;
    }
    const QString bin = rtnicpgForArch(arch());
    const QString body = QString("cd '%1' || exit 3\nchmod +x '%2' 2>/dev/null; '%2' /efuse /w /# %3 </dev/null\n")
                             .arg(realtekWorkDir(), realtekWorkDir() + "/" + bin)
                             .arg(nicNo);
    emit logMessage(QString("RTL8111H 网卡 %1：写入 MAC %2 ...").arg(nicNo).arg(normalizeMac(mac)));
    runAsRoot(body, 120000, [mac, done](bool ok, QString out) {
        const bool success = NicBurnManager::parseRealtekWrite(out, mac);
        done(ok && success, out);
    });
}

// ============================================================================
// YT6801
// ============================================================================
void NicBurnManager::compileYtHelper(std::function<void(bool, QString)> done)
{
    // 厂商 SDK（YTComponent）目录结构：
    //   <src>/Makefile                               顶层：先编 pciutils 再编工具，产物 cp 到根目录
    //   <src>/YTComponent/3rd/pciutils/pciutils-3.10.0/
    //   <src>/YTNicBurnHelper/yt_nic_burn_helper/    产物 Motorcomm_NIC_Burn_Helper
    // 必须用顶层 Makefile（目录内有多个 Makefile），工具依赖 pciutils 静态库，与架构强相关。
    const QString src = ytHelperDir();
    QString mk = src + "/Makefile";
    if (!QFile::exists(mk))
        mk = findFileRecursive(src, QLatin1String("Makefile"));   // 兼容：只给了工具子目录
    if (mk.isEmpty()) {
        done(false, QString("YT6801 工具目录中没有 Makefile，无法编译: %1").arg(src));
        return;
    }
    const QString wd = ytWorkDir();
    QString err;
    if (!QFile::exists(wd + "/.copied")) {
        QDir(wd).removeRecursively();
        if (!copyDirRecursive(src, wd, &err)) {
            done(false, err);
            return;
        }
        QFile f(wd + "/.copied");
        if (f.open(QIODevice::WriteOnly))
            f.write("ok");
    }
    const QString mkDir = QFileInfo(mk).path();
    const QString sub = mkDir == src ? QString() : mkDir.mid(src.length() + 1);

    // 压缩包解压常丢失脚本可执行位（pciutils 的 lib/configure 等），先统一补上
    const QString fixCmd = QString(
        "find '%1' -type f \\( -name configure -o -name '*.sh' -o -name '*.pl' "
        "-o -name release -o -name 'tag-release' \\) -exec chmod +x '{}' + 2>/dev/null; true").arg(wd);
    runAsUser(QString(), QStringList() << "bash" << "-c" << fixCmd, 10000,
              [this, wd, sub, done](bool, QString) {
    emit logMessage(QString("首次在本机编译 YT6801 烧录工具（架构 %1，含 pciutils，约 30~120 秒），之后直接复用...")
                        .arg(arch()));
    // 不并行：顶层 Makefile 内部串行 cd 两套源码，避免并行引发偶发失败
    runAsUser(wd + (sub.isEmpty() ? QString() : "/" + sub),
              QStringList() << "make", 600000,
              [this, wd, done](bool ok, QString out) {
        QString bin = findFileRecursive(wd, QLatin1String("Motorcomm_NIC_Burn_Helper"));
        if (!ok || bin.isEmpty()) {
            QStringList errs;
            for (const QString &l : out.split(QLatin1Char('\n')))
                if (l.contains(QLatin1String("error"), Qt::CaseInsensitive)
                    || l.contains(QLatin1String("No such file")) || l.contains(QLatin1String("not found"))
                    || l.contains(QLatin1String("Error")))
                    errs << l.trimmed();
            done(false, "YT6801 烧录工具编译失败：\n" + (errs.isEmpty() ? out.right(800) : errs.mid(0, 15).join("\n")));
            return;
        }
        const QString target = wd + "/Motorcomm_NIC_Burn_Helper";
        if (bin != target && !QFile::exists(target))
            QFile::copy(bin, target);
        QFile::setPermissions(target, QFile::permissions(target) | QFile::ExeOwner | QFile::ExeGroup | QFile::ExeOther);
        // 文档命令在工具目录下执行 "-ledsim yt6801.cfg"，cfg 必须与工具同目录
        const QString cfg = findFileRecursive(wd, QLatin1String("yt6801.cfg"));
        if (!cfg.isEmpty() && cfg != wd + "/yt6801.cfg" && !QFile::exists(wd + "/yt6801.cfg"))
            QFile::copy(cfg, wd + "/yt6801.cfg");
        done(true, QString("YT6801 烧录工具编译成功: %1").arg(target));
    });
    });
}

void NicBurnManager::ensureYtHelper(std::function<void(bool, QString)> done)
{
    QString why;
    if (!ytToolAvailable(&why)) {
        done(false, why);
        return;
    }
    const QString bin = ytHelperPath();
    if (QFile::exists(ytWorkDir() + "/Motorcomm_NIC_Burn_Helper") || QFile::exists(ytHelperDir() + "/Motorcomm_NIC_Burn_Helper")) {
        // 已有二进制：若在安装目录且只读，也直接在原地运行
        done(true, QString("YT6801 烧录工具就绪: %1").arg(bin));
        return;
    }
    compileYtHelper([done](bool ok, QString msg) { done(ok, msg); });
}

void NicBurnManager::ytListDev(std::function<void(bool, QString)> done)
{
    const QString body = QString("cd '%1' || exit 3\nchmod +x Motorcomm_NIC_Burn_Helper 2>/dev/null; "
                                 "'%2' -listdev </dev/null\n")
                             .arg(QFileInfo(ytHelperPath()).path(), ytHelperPath());
    runAsRoot(body, 60000, std::move(done));
}

void NicBurnManager::ytReadMac(int index, std::function<void(QString, QString)> done)
{
    const QString body = QString("cd '%1' || exit 3\n'%2' -mac -index %3 </dev/null\n")
                             .arg(QFileInfo(ytHelperPath()).path(), ytHelperPath()).arg(index);
    runAsRoot(body, 60000, [done](bool ok, QString out) {
        Q_UNUSED(ok)
        done(parseYtCurrentMac(out), out);
    });
}

void NicBurnManager::ytWriteMac(int index, const QString &mac,
                                std::function<void(bool, QString)> done)
{
    const QString body = QString("cd '%1' || exit 3\n'%2' -mac %3 -index %4 </dev/null\n")
                             .arg(QFileInfo(ytHelperPath()).path(), ytHelperPath())
                             .arg(normalizeMac(mac)).arg(index);
    emit logMessage(QString("YT6801 index %1：写入 MAC %2 ...").arg(index).arg(normalizeMac(mac)));
    runAsRoot(body, 120000, [done](bool ok, QString out) {
        done(ok && parseYtOk(out), out);
    });
}

void NicBurnManager::ytLedSim(int index, std::function<void(bool, QString)> done)
{
    const QString body = QString("cd '%1' || exit 3\n'%2' -ledsim yt6801.cfg -index %3 </dev/null\n")
                             .arg(QFileInfo(ytHelperPath()).path(), ytHelperPath()).arg(index);
    emit logMessage(QString("YT6801 index %1：LED 配置试刷（不写入 eFuse）...").arg(index));
    runAsRoot(body, 60000, [done](bool ok, QString out) {
        done(ok && parseYtOk(out), out);
    });
}

void NicBurnManager::ytLedApply(int index, std::function<void(bool, QString)> done)
{
    const QString body = QString("cd '%1' || exit 3\n'%2' -ledapp -confirm -index %3 </dev/null\n")
                             .arg(QFileInfo(ytHelperPath()).path(), ytHelperPath()).arg(index);
    emit logMessage(QString("YT6801 index %1：正式写入 LED 配置到 eFuse ...").arg(index));
    runAsRoot(body, 120000, [done](bool ok, QString out) {
        done(ok && parseYtOk(out), out);
    });
}

// ============================================================================
// LED 次数本地记账
// ============================================================================
static const char *kLedGroup = "nicBurnLed";

int NicBurnManager::ledApplyCount(const QString &pciAddr)
{
    QSettings settings("ELSKY", "TestClient");
    settings.beginGroup(kLedGroup);
    return settings.value(pciAddr, 0).toInt();
}

void NicBurnManager::incLedApplyCount(const QString &pciAddr)
{
    QSettings settings("ELSKY", "TestClient");
    settings.beginGroup(kLedGroup);
    settings.setValue(pciAddr, settings.value(pciAddr, 0).toInt() + 1);
}
