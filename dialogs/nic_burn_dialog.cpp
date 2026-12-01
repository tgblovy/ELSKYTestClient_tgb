#include "nic_burn_dialog.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QTimer>
#include <QVBoxLayout>

using ChipType = NicBurnManager::ChipType;
using NicInfo  = NicBurnManager::NicInfo;

// 自动换行的 QLabel 在布局里不会按内容撑高（行数多时会被裁掉），按实际文本行数设置最小高度
static void fitLabelHeight(QLabel *label, int width = 680)
{
    const int h = label->heightForWidth(width);
    if (h > 0)
        label->setMinimumHeight(h + 8);
}

// ============================================================================
// 构造 / 析构
// ============================================================================
NicBurnDialog::NicBurnDialog(QWidget *parent)
    : QDialog(parent)
    , m_mgr(new NicBurnManager(this))
{
    setObjectName("NicBurnDialog");
    setWindowTitle(QStringLiteral("网卡 MAC / 网口灯刷写"));
    resize(760, 620);
    setupUi();

    connect(m_mgr, &NicBurnManager::logMessage, this, [this](const QString &s) {
        appendLog(s);
        emit logMessage(s);
    });

    QTimer::singleShot(0, this, &NicBurnDialog::onDetect);
}

NicBurnDialog::~NicBurnDialog()
{
    releaseDriverAndLog();
}

void NicBurnDialog::closeEvent(QCloseEvent *e)
{
    if (m_burning) {
        QMessageBox::warning(this, QStringLiteral("请稍候"),
                             QStringLiteral("正在刷写，请等待当前操作完成后再关闭。"));
        e->ignore();
        return;
    }
    releaseDriverAndLog();
    QDialog::closeEvent(e);
}

void NicBurnDialog::reject()
{
    if (m_burning) {
        QMessageBox::warning(this, QStringLiteral("请稍候"),
                             QStringLiteral("正在刷写，请等待当前操作完成后再关闭。"));
        return;
    }
    releaseDriverAndLog();
    QDialog::reject();
}

// ============================================================================
// UI
// ============================================================================
void NicBurnDialog::setupUi()
{
    auto *root = new QVBoxLayout(this);

    // ---- 环境信息 ----
    auto *envBox = new QGroupBox(QStringLiteral("运行环境（自动识别）"), this);
    auto *envLay = new QVBoxLayout(envBox);
    m_envLabel = new QLabel(envBox);
    m_envLabel->setWordWrap(true);
    m_envLabel->setMinimumHeight(48);
    envLay->addWidget(m_envLabel);
    root->addWidget(envBox);

    // ---- 检测 ----
    auto *detBox = new QGroupBox(QStringLiteral("① 检测网卡"), this);
    auto *detLay = new QVBoxLayout(detBox);
    m_detectLabel = new QLabel(QStringLiteral("正在检测..."), detBox);
    m_detectLabel->setWordWrap(true);
    m_detectLabel->setMinimumHeight(48);   // 之后按实际行数自适应（见 onDetect）
    detLay->addWidget(m_detectLabel);
    m_detectBtn = new QPushButton(QStringLiteral("重新检测"), detBox);
    connect(m_detectBtn, &QPushButton::clicked, this, &NicBurnDialog::onDetect);
    detLay->addWidget(m_detectBtn, 0, Qt::AlignLeft);
    root->addWidget(detBox);

    // ---- 芯片选择 ----
    auto *chipBox = new QGroupBox(QStringLiteral("② 选择要刷写的网卡芯片"), this);
    auto *chipLay = new QHBoxLayout(chipBox);
    m_chipCombo = new QComboBox(chipBox);
    connect(m_chipCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &NicBurnDialog::onChipSelected);
    chipLay->addWidget(m_chipCombo, 1);
    root->addWidget(chipBox);

    // ---- 每卡 MAC 输入行 ----
    auto *rowsBox = new QGroupBox(QStringLiteral("③ 输入每个网卡的 MAC 地址（按系统识别顺序，网卡 1..N）"), this);
    auto *rowsWrap = new QVBoxLayout(rowsBox);
    m_rowsLayout = new QVBoxLayout;
    m_rowsLayout->setSpacing(6);
    rowsWrap->addLayout(m_rowsLayout);
    m_fillBtn = new QPushButton(QStringLiteral("按网卡 1 的 MAC 自动 +1 填充其余网卡"), rowsBox);
    connect(m_fillBtn, &QPushButton::clicked, this, &NicBurnDialog::onFillSequential);
    rowsWrap->addWidget(m_fillBtn, 0, Qt::AlignLeft);
    m_powerOffHint = new QCheckBox(
        QStringLiteral("我已知悉：MAC 写入 eFuse 后需关机并拔掉电源（AC off）后再开机才会生效"), rowsBox);
    rowsWrap->addWidget(m_powerOffHint);
    root->addWidget(rowsBox);

    // ---- 按钮 ----
    auto *btnLay = new QHBoxLayout;
    auto *closeBtn = new QPushButton(QStringLiteral("关闭"), this);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::reject);
    btnLay->addWidget(closeBtn);
    btnLay->addStretch(1);
    m_ledSimBtn = new QPushButton(QStringLiteral("LED 试刷（不写入）"), this);
    connect(m_ledSimBtn, &QPushButton::clicked, this, &NicBurnDialog::onLedSim);
    btnLay->addWidget(m_ledSimBtn);
    m_ledApplyBtn = new QPushButton(QStringLiteral("LED 正式写入（不可逆，每芯片最多 2 次）"), this);
    connect(m_ledApplyBtn, &QPushButton::clicked, this, &NicBurnDialog::onLedApply);
    btnLay->addWidget(m_ledApplyBtn);
    m_burnBtn = new QPushButton(QStringLiteral("刷写 MAC"), this);
    m_burnBtn->setDefault(true);
    connect(m_burnBtn, &QPushButton::clicked, this, &NicBurnDialog::onBurnMac);
    btnLay->addWidget(m_burnBtn);
    root->addLayout(btnLay);

    m_log = new QPlainTextEdit(this);
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(2000);
    m_log->setPlaceholderText(QStringLiteral("操作日志..."));
    root->addWidget(m_log, 1);

    setBusy(false);
}

void NicBurnDialog::appendLog(const QString &s)
{
    m_log->appendPlainText(s);
}

void NicBurnDialog::setBusy(bool busy)
{
    m_burning = busy;
    const bool en = !busy;
    m_detectBtn->setEnabled(en);
    m_chipCombo->setEnabled(en);
    m_fillBtn->setEnabled(en && m_targets.size() > 1);
    const bool yt = !m_targets.isEmpty() && m_targets.first().chip == NicBurnManager::ChipYT6801;
    m_burnBtn->setEnabled(en && !m_targets.isEmpty());
    m_ledSimBtn->setEnabled(en && yt);
    m_ledApplyBtn->setEnabled(en && yt);
    for (QLineEdit *e : m_macEdits)
        e->setEnabled(en);
}

// ============================================================================
// 检测
// ============================================================================
void NicBurnDialog::onDetect()
{
    m_nics = NicBurnManager::detectPciNics();
    m_ytDevs.clear();

    QString env = QString("%1  |  架构 %2  |  内核 %3")
                      .arg(NicBurnManager::osPrettyName(),
                           NicBurnManager::arch(), NicBurnManager::kernelRelease());
    const QString archMsg = NicBurnManager::archSupportMessage(NicBurnManager::arch());
    if (!archMsg.isEmpty())
        env += "\n" + archMsg;
    QString why;
    if (!m_mgr->realtekToolAvailable(&why))
        env += "\nRealtek 工具：" + why;
    if (!m_mgr->ytToolAvailable(&why))
        env += "\nYT6801 工具：" + why;
    m_envLabel->setText(env);
    fitLabelHeight(m_envLabel);

    if (m_nics.isEmpty()) {
        m_detectLabel->setText(QStringLiteral("未检测到任何 PCI 网卡，无法刷写。"));
    } else {
        QStringList lines;
        int no = 0;
        for (const NicInfo &n : m_nics) {
            ++no;
            QString l = QString("%1. %2").arg(no).arg(n.displayName());
            if (n.isDefaultRouteIf)
                l += QStringLiteral("  [当前默认路由网口，刷写期间会断网]");
            lines << l;
        }
        m_detectLabel->setText(lines.join(QLatin1Char('\n')));
    }

    // 芯片下拉：仅可刷写芯片；每种芯片按总线序编号 1..N 作为工具序号
    m_chipKinds.clear();
    for (const NicInfo &n : m_nics) {
        if (!n.isBurnSupported() || m_chipKinds.contains(n.chip))
            continue;
        m_chipKinds << n.chip;
        int idx = 0;
        if (n.chip == NicBurnManager::ChipRealtek8111H)
            idx = 1;                       // rtnicpg 的 /# N 从 1 起
        for (const NicInfo &m : m_nics)
            if (m.chip == n.chip)
                const_cast<NicInfo &>(m).toolIndex = idx++;
    }
    const int keep = m_chipCombo->currentIndex();
    m_chipCombo->blockSignals(true);
    m_chipCombo->clear();
    for (ChipType c : m_chipKinds) {
        int count = 0;
        for (const NicInfo &n : m_nics)
            if (n.chip == c) ++count;
        m_chipCombo->addItem(QString("%1  ×%2").arg(NicBurnManager::chipTypeToString(c)).arg(count), int(c));
    }
    m_chipCombo->blockSignals(false);
    const int idx = m_chipKinds.isEmpty() ? -1
                    : (keep >= 0 && keep < m_chipKinds.size() ? keep : 0);
    m_chipCombo->setCurrentIndex(idx);
    onChipSelected(idx);

    if (m_chipKinds.isEmpty() && !m_nics.isEmpty())
        m_detectLabel->setText(m_detectLabel->text()
                               + QStringLiteral("\n\n检测到的网卡均不是 RTL8111H / YT6801，暂不支持刷写。"));
    if (m_chipKinds.size() >= 2)
        m_detectLabel->setText(m_detectLabel->text()
                               + QStringLiteral("\n\n检测到多种可刷写芯片，点击“刷写 MAC”时会先让您选择芯片。"));
    fitLabelHeight(m_detectLabel);
}

// ============================================================================
// 芯片选择 / 输入行
// ============================================================================
void NicBurnDialog::onChipSelected(int idx)
{
    m_targets.clear();
    if (idx >= 0 && idx < m_chipKinds.size())
        for (const NicInfo &n : m_nics)
            if (n.chip == m_chipKinds.at(idx))
                m_targets << n;
    rebuildMacRows();
    setBusy(m_burning);
}

void NicBurnDialog::rebuildMacRows()
{
    for (QLabel *l : m_rowLabels) { m_rowsLayout->removeWidget(l); l->deleteLater(); }
    for (QLineEdit *e : m_macEdits) { m_rowsLayout->removeWidget(e); e->deleteLater(); }
    m_rowLabels.clear();
    m_macEdits.clear();

    int no = 0;
    for (const NicInfo &n : m_targets) {
        ++no;
        auto *row = new QHBoxLayout;
        QString text = QString("网卡 %1  %2  %3").arg(no).arg(n.chipName(), n.pciAddr);
        if (!n.netIf.isEmpty())
            text += "  " + n.netIf;
        if (n.isDefaultRouteIf)
            text += QStringLiteral("  [默认路由网口]");
        auto *lab = new QLabel(text, this);
        auto *edit = new QLineEdit(this);
        edit->setPlaceholderText(QStringLiteral("例如 00:E0:4C:68:00:02（留空=跳过该网卡）"));
        edit->setClearButtonEnabled(true);
        row->addWidget(lab);
        row->addWidget(edit, 1);
        m_rowsLayout->addLayout(row);
        m_rowLabels << lab;
        m_macEdits << edit;
    }
    if (m_targets.isEmpty()) {
        auto *lab = new QLabel(QStringLiteral("（没有可刷写的网卡芯片）"), this);
        m_rowsLayout->addWidget(lab);
        m_rowLabels << lab;
    }
}

void NicBurnDialog::onFillSequential()
{
    if (m_macEdits.isEmpty())
        return;
    QString cur = m_macEdits.first()->text().trimmed();
    if (!NicBurnManager::isValidUnicastMac(cur)) {
        QMessageBox::warning(this, QStringLiteral("提示"),
                             QStringLiteral("请先在网卡 1 输入合法的 MAC 地址（如 00:E0:4C:68:00:02）。"));
        return;
    }
    cur = NicBurnManager::normalizeMac(cur);
    for (int i = 1; i < m_macEdits.size(); ++i) {
        if (!NicBurnManager::incrementMac(&cur)) {
            appendLog(QStringLiteral("MAC 递增溢出，停止填充。"));
            break;
        }
        m_macEdits.at(i)->setText(cur);
    }
}

// ============================================================================
// 刷写 MAC
// ============================================================================
void NicBurnDialog::onBurnMac()
{
    if (m_burning || m_targets.isEmpty())
        return;

    // 需求 4：多种可刷写芯片时，先弹框让用户选择本次要刷的芯片
    if (m_chipKinds.size() >= 2) {
        QStringList names;
        for (ChipType c : m_chipKinds)
            names << NicBurnManager::chipTypeToString(c);
        bool ok = false;
        const int cur = m_chipCombo->currentIndex();
        const QString sel = QInputDialog::getItem(
            this, QStringLiteral("选择要刷写的网卡芯片"),
            QStringLiteral("检测到 %1 种可刷写网卡芯片，请选择本次要刷写的芯片：").arg(names.size()),
            names, (cur >= 0 && cur < names.size()) ? cur : 0, false, &ok);
        if (!ok)
            return;
        const int si = names.indexOf(sel);
        if (si >= 0 && si != cur) {
            m_chipCombo->setCurrentIndex(si);   // 触发 onChipSelected 重建输入行
            QMessageBox::information(
                this, QStringLiteral("已切换芯片"),
                QStringLiteral("已切换为 %1，请核对下方每个网卡的 MAC 输入框后再点击“刷写 MAC”。").arg(sel));
            return;
        }
    }

    if (!m_powerOffHint->isChecked()) {
        QMessageBox::warning(this, QStringLiteral("请先确认"),
                             QStringLiteral("请先勾选“我已知悉：MAC 写入 eFuse 后需关机并拔掉电源后再开机才会生效”。"));
        return;
    }

    // 校验输入：合法、不重复；留空 = 跳过该网卡
    QList<QPair<int, QString>> jobs;
    QStringList used;
    QStringList problems;
    for (int i = 0; i < m_macEdits.size(); ++i) {
        const QString raw = m_macEdits.at(i)->text().trimmed();
        if (raw.isEmpty())
            continue;
        const QString mac = NicBurnManager::normalizeMac(raw);
        if (!NicBurnManager::isValidUnicastMac(mac)) {
            problems << QString("网卡 %1：%2 不是合法的单播 MAC（6 组十六进制；不能全 0/全 F；首字节不能为奇数）")
                            .arg(i + 1).arg(raw);
            continue;
        }
        if (used.contains(mac)) {
            problems << QString("网卡 %1：%2 与其他网卡重复").arg(i + 1).arg(mac);
            continue;
        }
        used << mac;
        jobs << qMakePair(i, mac);
    }
    if (!problems.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("MAC 校验未通过"), problems.join(QLatin1Char('\n')));
        return;
    }
    if (jobs.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("提示"),
                                 QStringLiteral("请至少为一个网卡输入 MAC 地址（留空表示跳过该网卡）。"));
        return;
    }

    const ChipType chip = m_targets.first().chip;
    if (chip == NicBurnManager::ChipRealtek8111H) {
        QString why;
        if (!m_mgr->realtekToolAvailable(&why)) {
            QMessageBox::critical(this, QStringLiteral("无法刷写"), why);
            return;
        }
        for (int i = 0; i < m_targets.size(); ++i) {
            if (!m_targets.at(i).isDefaultRouteIf || m_macEdits.at(i)->text().trimmed().isEmpty())
                continue;
            const auto r = QMessageBox::question(
                this, QStringLiteral("确认刷写"),
                QStringLiteral("网卡 %1（%2）是当前默认路由网口，刷写期间网络会中断，是否继续？")
                    .arg(i + 1).arg(m_targets.at(i).netIf));
            if (r != QMessageBox::Yes)
                return;
        }
    }

    QStringList plan;
    for (const auto &j : jobs)
        plan << QString("网卡 %1（%2）→ %3")
                    .arg(j.first + 1).arg(m_targets.at(j.first).pciAddr, j.second);
    const auto r = QMessageBox::question(
        this, QStringLiteral("确认刷写 MAC"),
        QStringLiteral("即将向 eFuse 写入以下 MAC（写入次数有限，请再次核对）：\n\n%1\n\n确定刷写？")
            .arg(plan.join(QLatin1Char('\n'))));
    if (r != QMessageBox::Yes)
        return;

    m_queue = jobs;
    m_results.clear();
    setBusy(true);
    appendLog(QString("── 开始刷写 %1 个网卡 ──").arg(jobs.size()));

    if (chip == NicBurnManager::ChipYT6801) {
        // 工具若是源码（YTComponent）形式，首次在本机按架构编译并缓存
        m_mgr->ensureYtHelper([this](bool ok, const QString &msg) {
            appendLog(msg);
            if (!ok) {
                setBusy(false);
                QMessageBox::critical(this, QStringLiteral("YT6801 工具准备失败"), msg);
                return;
            }
            startBurnNext();
        });
        return;
    }

    // RTL8111H：先按需编译并接管驱动
    QStringList addrs;
    for (const NicInfo &n : m_targets)
        addrs << n.pciAddr;
    appendLog(QStringLiteral("准备 Realtek 刷写驱动（首次需在本机编译，约 10~60 秒）..."));
    m_mgr->ensureRealtekDriver(addrs, [this](bool ok, const QString &out) {
        appendLog(out.trimmed());
        if (!ok) {
            setBusy(false);
            QMessageBox::critical(this, QStringLiteral("驱动准备失败"), out);
            return;
        }
        startBurnNext();
    });
}

void NicBurnDialog::resolveYtIndex(const QString &pciAddr, std::function<void(int, QString)> done)
{
    auto lookup = [pciAddr, done](const QList<NicBurnManager::YtDeviceInfo> &devs) {
        for (const auto &d : devs) {
            if (d.pciAddr.compare(pciAddr, Qt::CaseInsensitive) == 0) {
                if (!d.available) {
                    done(-1, QString("工具报告该网卡不可用（not available），驱动接口初始化失败，无法刷写。"));
                    return;
                }
                QString note;
                if (!d.enabled)
                    note = QStringLiteral("警告：工具报告该网口未启用（not enabled），建议先启用网口后再试。");
                done(d.index, note);
                return;
            }
        }
        QStringList got;
        for (const auto &d : devs) got << QString("%1").arg(d.pciAddr);
        done(-1, QString("刷写工具 -listdev 未识别到网卡 %1（工具识别到：%2）。")
                     .arg(pciAddr, got.isEmpty() ? QStringLiteral("无") : got.join(", ")));
    };

    if (!m_ytDevs.isEmpty()) {
        lookup(m_ytDevs);
        return;
    }
    m_mgr->ytListDev([this, lookup](bool ok, const QString &out) {
        appendLog(out.trimmed());
        m_ytDevs = NicBurnManager::parseYtListDevInfo(out);
        if (m_ytDevs.isEmpty()) {
            if (!ok || out.contains(QLatin1String("no YT6801 device"), Qt::CaseInsensitive))
                appendLog(QStringLiteral("工具未发现任何 YT6801 设备。"));
        }
        lookup(m_ytDevs);
    });
}

void NicBurnDialog::startBurnNext()
{
    if (m_queue.isEmpty()) {
        finishBurnSession(QString());
        return;
    }
    const auto job = m_queue.takeFirst();
    const int pos = job.first;
    const QString mac = job.second;
    const NicInfo &n = m_targets.at(pos);

    if (n.chip == NicBurnManager::ChipYT6801) {
        resolveYtIndex(n.pciAddr, [this, pos, mac](int idx, const QString &note) {
            if (!note.isEmpty())
                appendLog(note);
            if (idx < 0) {
                m_results << QString("网卡 %1：%2 %3").arg(pos + 1).arg(mac, note);
                startBurnNext();
                return;
            }
            m_mgr->ytWriteMac(idx, mac, [this, pos, idx, mac](bool ok, const QString &out) {
                appendLog(out.trimmed());
                if (!ok) {
                    m_results << QString("网卡 %1：%2 刷写失败").arg(pos + 1).arg(mac);
                    startBurnNext();
                    return;
                }
                m_mgr->ytReadMac(idx, [this, pos, mac](const QString &back, const QString &) {
                    if (NicBurnManager::normalizeMac(back) == mac)
                        m_results << QString("网卡 %1：%2 刷写成功 ✓").arg(pos + 1).arg(mac);
                    else
                        m_results << QString("网卡 %1：已写入 %2，但回读为 %3，请人工复核")
                                         .arg(pos + 1).arg(mac, back.isEmpty() ? "?" : back);
                    startBurnNext();
                });
            });
        });
        return;
    }

    // RTL8111H：pgdrv 设备序号 = 绑定顺序 = m_targets 总线序，从 1 起
    const int nicNo = pos + 1;
    m_mgr->realtekWrite(nicNo, mac, [this, pos, nicNo, mac](bool ok, const QString &out) {
        appendLog(out.trimmed());
        if (!ok) {
            m_results << QString("网卡 %1：%2 刷写失败").arg(pos + 1).arg(mac);
            startBurnNext();
            return;
        }
        m_mgr->realtekRead(nicNo, [this, pos, mac](const NicBurnManager::RealtekReadResult &r) {
            if (NicBurnManager::normalizeMac(r.mac) == mac)
                m_results << QString("网卡 %1：%2 刷写成功 ✓").arg(pos + 1).arg(mac);
            else
                m_results << QString("网卡 %1：已写入 %2，但回读为 %3，请人工复核")
                                 .arg(pos + 1).arg(mac, r.mac.isEmpty() ? "?" : r.mac);
            startBurnNext();
        });
    });
}

void NicBurnDialog::finishBurnSession(const QString &summary)
{
    setBusy(false);
    releaseDriverAndLog();
    const QString all = m_results.join(QLatin1Char('\n'));
    const bool allOk = !m_results.isEmpty()
                       && !all.contains(QStringLiteral("失败"))
                       && !all.contains(QStringLiteral("复核"));
    const QString text = (summary + all).trimmed();
    appendLog("── 刷写结束 ──");
    if (allOk)
        QMessageBox::information(this, QStringLiteral("刷写 MAC 成功"),
                                 text + QStringLiteral("\n\n请关机并拔掉电源（AC off）后再开机，新 MAC 才会生效。"));
    else
        QMessageBox::warning(this, QStringLiteral("刷写结果"), text);
}

// ============================================================================
// YT6801 LED
// ============================================================================
void NicBurnDialog::onLedSim()
{
    if (m_burning || m_targets.isEmpty() || m_targets.first().chip != NicBurnManager::ChipYT6801)
        return;
    bool ok = false;
    QStringList items;
    for (int i = 0; i < m_targets.size(); ++i)
        items << QString("网卡 %1  %2").arg(i + 1).arg(m_targets.at(i).pciAddr);
    const QString sel = QInputDialog::getItem(this, QStringLiteral("LED 试刷 - 选择网卡"),
                                              QStringLiteral("请选择要进行 LED 试刷的 YT6801 网卡："),
                                              items, 0, false, &ok);
    if (!ok || sel.isEmpty())
        return;
    const int i = items.indexOf(sel);
    const int idx = m_targets.at(i).toolIndex;

    setBusy(true);
    m_mgr->ensureYtHelper([this, idx, i](bool ready, const QString &msg) {
      if (!ready) {
        appendLog(msg);
        setBusy(false);
        QMessageBox::critical(this, QStringLiteral("YT6801 工具准备失败"), msg);
        return;
      }
      appendLog(msg);
      resolveYtIndex(m_targets.at(i).pciAddr, [this, i](int idx, const QString &note) {
      if (!note.isEmpty()) appendLog(note);
      if (idx < 0) { setBusy(false); QMessageBox::warning(this, QStringLiteral("无法定位网卡"), note); return; }
      m_mgr->ytLedSim(idx, [this, i, idx](bool ok2, const QString &out) {
        appendLog(out.trimmed());
        setBusy(false);
        if (!ok2) {
            QMessageBox::warning(this, QStringLiteral("LED 试刷失败"), out);
            return;
        }
        const auto r = QMessageBox::question(
            this, QStringLiteral("请观察网口灯"),
            QStringLiteral("LED 配置已试刷到 网卡 %1（%2），尚未写入 eFuse。\n\n"
                           "请现在观察该网口指示灯：绿灯常亮、橙灯闪烁 为正常。\n\n"
                           "灯状态是否正确？")
                .arg(i + 1).arg(m_targets.at(i).pciAddr));
        if (r == QMessageBox::Yes) {
            QMessageBox::information(this, QStringLiteral("下一步"),
                                     QStringLiteral("灯状态正确。如需固化，请点击“LED 正式写入（不可逆）”，"
                                                    "该操作每颗芯片最多只能执行 2 次！"));
        } else {
            QMessageBox::information(this, QStringLiteral("下一步"),
                                     QStringLiteral("灯状态不正确，请不要正式写入。请检查 yt6801.cfg 配置后重试。"));
        }
      });
      });
    });
}

void NicBurnDialog::onLedApply()
{
    if (m_burning || m_targets.isEmpty() || m_targets.first().chip != NicBurnManager::ChipYT6801)
        return;
    bool ok = false;
    QStringList items;
    QList<int> counts;
    for (int i = 0; i < m_targets.size(); ++i) {
        items << QString("网卡 %1  %2").arg(i + 1).arg(m_targets.at(i).pciAddr);
        counts << NicBurnManager::ledApplyCount(m_targets.at(i).pciAddr);
    }
    const QString sel = QInputDialog::getItem(this, QStringLiteral("LED 正式写入 - 选择网卡"),
                                              QStringLiteral("请选择要正式写入 LED 配置的 YT6801 网卡："),
                                              items, 0, false, &ok);
    if (!ok || sel.isEmpty())
        return;
    const int i = items.indexOf(sel);
    const NicInfo &n = m_targets.at(i);

    // 本地记账：最多 2 次
    const int used = NicBurnManager::ledApplyCount(n.pciAddr);
    if (used >= 2) {
        QMessageBox::critical(this, QStringLiteral("已无法再次写入"),
                              QStringLiteral("网卡 %1（%2）的 LED 配置已正式写入 %3 次。\n"
                                             "YT6801 每颗芯片的 LED 配置最多只能写入 2 次，之后将无法再刷入！")
                                  .arg(i + 1).arg(n.pciAddr).arg(used));
        return;
    }
    QString warn = QStringLiteral(
        "即将把 LED 配置【正式写入】网卡 %1（%2）的 eFuse。\n\n"
        "⚠ YT6801 网口灯配置每颗芯片最多只能刷 2 次，刷完后就再也刷不进去了！\n"
        "本机记录该网卡已写入 %3 次，本次将是第 %4 次。\n\n"
        "请确认已先做过“LED 试刷”且灯状态正确（绿灯常亮、橙灯闪烁）。\n\n确定正式写入？")
                       .arg(i + 1).arg(n.pciAddr).arg(used).arg(used + 1);
    if (QMessageBox::warning(this, QStringLiteral("⚠ 正式写入 LED 配置（不可逆）"), warn,
                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    // 二次确认
    if (QMessageBox::warning(this, QStringLiteral("再次确认"),
                             QStringLiteral("此操作不可逆！再次确认要向 网卡 %1 正式写入 LED 配置？")
                                 .arg(i + 1),
                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;

    setBusy(true);
    m_mgr->ensureYtHelper([this, i, n](bool ready, const QString &msg) {
      if (!ready) {
        appendLog(msg);
        setBusy(false);
        QMessageBox::critical(this, QStringLiteral("YT6801 工具准备失败"), msg);
        return;
      }
      appendLog(msg);
      resolveYtIndex(n.pciAddr, [this, i, n](int idx, const QString &note) {
      if (!note.isEmpty()) appendLog(note);
      if (idx < 0) { setBusy(false); QMessageBox::warning(this, QStringLiteral("无法定位网卡"), note); return; }
      m_mgr->ytLedApply(idx, [this, i, n](bool ok2, const QString &out) {
        appendLog(out.trimmed());
        setBusy(false);
        if (!ok2) {
            QMessageBox::warning(this, QStringLiteral("LED 正式写入失败"), out);
            return;
        }
        NicBurnManager::incLedApplyCount(n.pciAddr);
        QMessageBox::information(
            this, QStringLiteral("LED 配置写入成功"),
            QStringLiteral("网卡 %1（%2）LED 配置已正式写入（本机记录第 %3/2 次）。\n"
                           "该配置不可逆，请勿再重复写入。")
                .arg(i + 1).arg(n.pciAddr).arg(NicBurnManager::ledApplyCount(n.pciAddr)));
      });
      });
    });
}

void NicBurnDialog::releaseDriverAndLog()
{
    if (m_mgr && m_mgr->realtekDevicesUnbound()) {
        appendLog(QStringLiteral("恢复网卡驱动（rmmod pgdrv → 重新绑定 r8169）..."));
        m_mgr->releaseRealtekDriver([this](bool ok, const QString &out) {
            if (!out.trimmed().isEmpty())
                appendLog(out.trimmed());
            if (!ok)
                appendLog(QStringLiteral("[恢复网卡驱动失败，可能需要重启或手动: sudo rmmod pgdrv]"));
        });
    }
}
