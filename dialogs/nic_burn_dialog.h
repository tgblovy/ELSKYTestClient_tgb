#ifndef NIC_BURN_DIALOG_H
#define NIC_BURN_DIALOG_H

// ============================================================================
// 网卡 MAC / 网口灯 刷写对话框（基础测试 → "网卡MAC刷写"）
// [2026-11-28] 新增
//
// 流程：
//   打开 → 自动检测网卡（PCI）→ 列出芯片型号
//   多种可刷写芯片 → 弹框让用户选择本次要刷的芯片
//   同芯片多网卡 → 每个网卡一行 MAC 输入框（网卡 1..N，按总线序）
//   "刷写 MAC" → 校验 → RTL8111H：编译/加载 pgdrv → 逐卡写 → 回读校验 → 释放驱动
//                → YT6801：-mac <addr> -index N → 回读校验
//   YT6801 额外 "LED 灯配置"：试刷 → 用户确认灯态 → 强警告(最多 2 次) → 正式写入
// ============================================================================

#include <QDialog>
#include <QList>
#include <functional>

#include "nic_burn_manager.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QPlainTextEdit;
class QVBoxLayout;
class QCheckBox;

class NicBurnDialog : public QDialog
{
    Q_OBJECT
public:
    explicit NicBurnDialog(QWidget *parent = nullptr);
    ~NicBurnDialog() override;

signals:
    void logMessage(const QString &msg);

protected:
    void closeEvent(QCloseEvent *e) override;
    void reject() override;

private slots:
    void onDetect();
    void onChipSelected(int idx);
    void onBurnMac();
    void onLedSim();
    void onLedApply();
    void onFillSequential();

private:
    void setupUi();
    void appendLog(const QString &s);
    void setBusy(bool busy);
    void rebuildMacRows();
    void startBurnNext();                 // 依次处理 m_queue
    // YT6801：用工具 -listdev 的结果把 PCI 地址映射为工具 index（并检查可用状态）
    void resolveYtIndex(const QString &pciAddr, std::function<void(int, QString)> done);
    void finishBurnSession(const QString &summary);
    void releaseDriverAndLog();           // 对话框关闭/刷写结束时恢复 r8169

    NicBurnManager *m_mgr = nullptr;
    QList<NicBurnManager::NicInfo> m_nics;        // 本次检测到的全部网卡
    QList<NicBurnManager::NicInfo> m_targets;     // 当前芯片的待刷网卡（总线序）
    QList<NicBurnManager::ChipType> m_chipKinds;  // 出现过的芯片种类

    // UI
    QComboBox *m_chipCombo = nullptr;
    QLabel *m_envLabel = nullptr;
    QLabel *m_detectLabel = nullptr;
    QPushButton *m_detectBtn = nullptr;
    QPushButton *m_burnBtn = nullptr;
    QPushButton *m_ledSimBtn = nullptr;
    QPushButton *m_ledApplyBtn = nullptr;
    QPushButton *m_fillBtn = nullptr;
    QCheckBox *m_powerOffHint = nullptr;
    QPlainTextEdit *m_log = nullptr;
    QVBoxLayout *m_rowsLayout = nullptr;
    QList<QLineEdit *> m_macEdits;       // 与 m_targets 一一对应
    QList<QLabel *> m_rowLabels;

    // 刷写队列
    QList<QPair<int, QString>> m_queue;   // (m_targets 中的序号, mac)
    QList<NicBurnManager::YtDeviceInfo> m_ytDevs;   // 本次会话 -listdev 结果（缓存）
    QStringList m_results;
    bool m_burning = false;
};

#endif // NIC_BURN_DIALOG_H
