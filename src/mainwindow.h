#pragma once

#include <string>

#include <QLabel>
#include <QLineEdit>
#include <QList>
#include <QMap>
#include <QMainWindow>
#include <QComboBox>
#include <QPushButton>
#include <QSystemTrayIcon>
#include <QProcess>
#include <QCheckBox>
#include <QMessageBox>
#include <QPointer>
#include <QTimer>

struct ActiveVideoWindow {
    int slot = 0;
    quintptr hwnd = 0;
};

class QMenu;
class QAction;
class AirPlayWorker;
class LogViewer;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    static constexpr int RestartExitCode = 100;

    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

protected:
    void closeEvent(QCloseEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private slots:
    void onTrayActivated(QSystemTrayIcon::ActivationReason reason);
    void toggleAutostart(bool checked);
    void showLicense();
    void openSettingsFile();
    void openListArgsFile();
    void openCurrentLog();
    void quit();
    void onAirplayStarted();
    void onAirplayStopped();
    void onAirplayError(const QString &message);
    void toggleBle(bool checked); // bluetooth
    void toggleForceFullscreen(bool checked);
    void onRendererChanged(int index);
    void onInterfaceChanged(int index);
    void onApplyAirplayName();
    void onToggleSettingsLock();
    void onChangePassword();
    void onFocusComboChanged(int index);
    void onGridLayoutClicked();
    void onRetileClicked();
    void pollVideoWindows();
    void toggleFocusForHwnd(quintptr hwndValue);


private:
    void startServer();
    void stopServer();
    void setupTray();
    void setupUI();
    void updateStatus();
    void startBluetoothBeacon(const QString &path);
    void stopBluetoothBeacon();
    void forwardBluetoothOutput(bool finished = false);
    void applyRendererAndFullscreenArgs(QStringList &args);
    void applyAntiFreezeArgs(QStringList &args);
    void applyAirplayNameArgs(QStringList &args, int screenIndex);
    QString machineUniqueMacForSlot(int screenIndex) const;
    void populateNetworkInterfaces();
    bool applySelectedNetworkInterfaceEnv();
    QString currentAirplayName() const;
    void startExtraWorkerSlot(int slot);
    void stopExtraWorkerSlot(int slot);
    void stopExtraWorkers();
    void updateStandbyWorkers();
    void ensureWorkerJobObject();
    void assignProcessToJob(QProcess *process);
    void installMouseHook();
    void uninstallMouseHook();
    void tileActiveWindows();
    void syncFocusCombo();
    void setSettingsUnlocked(bool unlocked);
    bool verifyAdminPassword(const QString &password) const;
    void saveAdminPassword(const QString &password);
    void ensureDefaultAdminPassword();

    QProcess *m_beacon = nullptr;
    QByteArray m_beaconOutput;

    QStringList getArgumentsFromFile();
    void ensureSettingsFileExists();
    QString userArgumentsPath() const;
    QString machineArgumentsPath() const;
    QString activeArgumentsPath() const;
    QString expandEnvironmentVariables(const QString &content) const;
    bool ensureBonjourServiceInstalled();
    bool isWindowsServicePresent(const std::wstring &serviceName) const;
    void restartApplication();

    bool isAutostartEnabled() const;
    void setAutostart(bool enabled);

    QCheckBox *m_bleCheckbox = nullptr;
    QCheckBox *m_fullscreenCheckbox = nullptr;
    QComboBox *m_rendererCombo = nullptr;
    QComboBox *m_interfaceCombo = nullptr;
    QLineEdit *m_airplayNameEdit = nullptr;
    QPushButton *m_applyNameBtn = nullptr;
    QComboBox *m_focusScreenCombo = nullptr;
    QPushButton *m_gridBtn = nullptr;
    QPushButton *m_retileBtn = nullptr;
    QPushButton *m_lockBtn = nullptr;
    QPushButton *m_changePassBtn = nullptr;
    QSystemTrayIcon *m_tray = nullptr;
    QMenu *m_trayMenu = nullptr;
    QAction *m_statusAction = nullptr;

    QCheckBox *m_autostartCheckbox = nullptr;
    QPushButton *m_settingsBtn = nullptr;
    QPushButton *m_listargsBtn = nullptr;
    QPushButton *m_licenseBtn = nullptr;
    QLabel *m_statusLabel = nullptr;

    static constexpr int MaxSimultaneousScreens = 8;

    QPointer<AirPlayWorker> m_worker;
    QStringList m_baseWorkerArgs;
    QMap<int, QProcess *> m_extraWorkers;
    void *m_workerJobHandle = nullptr;
    void *m_mouseHookHandle = nullptr;
    QTimer *m_windowMonitorTimer = nullptr;
    QList<ActiveVideoWindow> m_activeWindows;
    int m_focusedSlot = 0; // 0 = Grid mode, 1..N = Focus mode on that slot
    QPointer<LogViewer> m_logViewer;

    bool m_running = false;
    bool m_quitting = false;
    bool m_settingsUnlocked = false;
};
