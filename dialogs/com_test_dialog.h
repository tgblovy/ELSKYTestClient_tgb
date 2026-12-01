#ifndef COM_TEST_DIALOG_H
#define COM_TEST_DIALOG_H

#include <QDialog>
#include <QComboBox>
#include <QLineEdit>
#include <QTextEdit>
#include <QPushButton>
#include <QCheckBox>
#include <QSpinBox>
#include <QTimer>
#include <QLabel>
#include <QList>
#include <QString>

#ifdef QT_SERIALPORT_LIB
#include <QSerialPort>
#include <QSerialPortInfo>
#endif

class ComTestDialog : public QDialog
{
    Q_OBJECT

public:
    ComTestDialog(QWidget *parent = nullptr);
    ~ComTestDialog();

private slots:
    void onConnectDisconnect();
    void onSendData();
    void onClearData();
    void onOpenFile();          // 新增：打开文件
    void onSendFile();          // 新增：发送文件
    void onSaveWindow();         // 新增：保存窗口
    void onClearWindow();        // 新增：清除窗口
    void onHelp();               // 新增：帮助
    void onHexDisplayChanged(int state);    // 新增：HEX显示
    void onHexSendChanged(int state);       // 新增：HEX发送
    void onDTRChanged(int state);           // 新增：DTR控制
    void onRTSChanged(int state);           // 新增：RTS控制
    void onAutoSendChanged(int state);      // 新增：定时发送
    void onAutoSendTimer();                 // 新增：定时发送触发

protected:
    // [2026-11-21 默认300字符] 首次点击输入框时清除默认填充文本
    bool eventFilter(QObject *watched, QEvent *event) override;

#ifdef QT_SERIALPORT_LIB
    void onReadyRead();
    void onSerialPortError(QSerialPort::SerialPortError error);
    // [2026-11-12] 串口断链自愈：系统睡眠/休眠恢复、USB 重枚举、热插拔通用
    void onReconnectTimer();        // 退避重连
    void onPortHealthCheck();       // 设备节点存在性体检（覆盖静默失效）
#endif

private:
    void setupUI();
    void onSendDataSilent();
    void checkPermissions();
    void setupSerialPortPermissions(const QStringList &portPaths);
    void initializeSerialPort();

    // 新增：HEX转换函数
    static QString bytesToHex(const QByteArray &data);
    static QByteArray hexToBytes(const QString &hex);
    static QString textToHexDisplay(const QString &text);

#ifdef QT_SERIALPORT_LIB
    void checkAndRefreshPortList(const QList<QSerialPortInfo> &ports);
    void refreshSerialPortList(const QList<QSerialPortInfo> &ports, const QStringList &problemPorts);

    // [2026-11-12] 串口断链自愈（与发行版/桌面环境无关，纯 Qt 实现）
    void startPortRecovery(const QString &reason);
    void stopPortRecovery(bool recovered);
    bool tryReopenPort();
    QString resolvePortNameForRecovery() const;
    void logRecovery(const QString &body);
#endif

    QComboBox *comPortCombo;
    QComboBox *baudRateCombo;
    QComboBox *dataBitsCombo;
    QComboBox *stopBitsCombo;
    QComboBox *parityCombo;
    QComboBox *flowControlCombo;

    QLineEdit *sendDataEdit;
    QTextEdit *receiveDataEdit;

    QPushButton *connectButton;
    QPushButton *sendButton;
    QPushButton *clearButton;

    // 新增控件
    QCheckBox *hexDisplayCheck;
    QCheckBox *hexSendCheck;
    QCheckBox *dtrCheck;
    QCheckBox *rtsCheck;
    QCheckBox *autoSendCheck;
    QSpinBox *autoSendIntervalSpin;
    QPushButton *autoSendButton;
    QPushButton *openFileButton;
    QPushButton *sendFileButton;
    QPushButton *saveWindowButton;
    QPushButton *clearWindowButton;
    QPushButton *helpButton;
    QTimer *autoSendTimer;

    // 新增：收发计数显示
    QLabel *txCountLabel;       // 发送字符数标签
    QLabel *rxCountLabel;       // 接收字符数标签
    void updateCountDisplay();  // 更新计数显示

    // 顺序必须与构造函数初始化列表一致（避免 -Wreorder 警告）
    quint64 txByteCount;        // 累计发送字节数
    quint64 rxByteCount;        // 累计接收字节数

#ifdef QT_SERIALPORT_LIB
    QSerialPort *serialPort;
#endif
    bool isConnected;
    bool hexDisplayMode;
    bool hexSendMode;
    QByteArray receiveBuffer;

    // [2026-11-21 默认300字符] 输入框当前内容是否为默认填充的300字符。
    // true = 用户还没动过输入框（发送时直接用默认300字符）；
    // false = 用户已点击/修改过（发送时用用户实际输入的内容）。
    bool sendDataIsDefault;

#ifdef QT_SERIALPORT_LIB
    // [2026-11-12] 断链自愈状态。
    // 不放入构造函数初始化列表（避免 -Wreorder），统一在构造函数体内赋值；
    // 就地初始化是额外保险，保证析构/异常路径下指针可安全判空。
    QTimer *recoveryTimer = nullptr;         // 退避重连（singleShot）
    QTimer *healthCheckTimer = nullptr;      // 设备节点存在性体检
    int recoveryAttempt = 0;
    bool recovering = false;
    bool recoverySlowMode = false;
    bool healthCheckEligible = false;        // 该端口能否被 QSerialPortInfo 枚举到
    QString recoveryPortName;                // 断开前的端口短名
    QString recoverySerialNumber;            // 断开前设备序列号（端口漂移找回用）
    QString lastRecoveryLog;                 // 日志节流
#endif
};

#endif // COM_TEST_DIALOG_H