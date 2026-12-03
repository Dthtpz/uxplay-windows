#include "mainwindow.h"
#include "airplayworker.h"
#include "logviewer.h"
#include "mdns_responder.hpp"
#include <algorithm>
#include <cstdlib>
#include <windows.h>
#include <winsvc.h>
#include <io.h>

#include <QProcess>
#include <QAction>
#include <QApplication>
#include <QCryptographicHash>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHideEvent>
#include <QHostAddress>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QMenu>
#include <QMessageBox>
#include <QNetworkInterface>
#include <QPushButton>
#include <QProcessEnvironment>
#include <QRandomGenerator>
#include <QSettings>
#include <QStandardPaths>
#include <QStyle>
#include <QSysInfo>
#include <QSystemTrayIcon>
#include <QComboBox>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QTextStream>

namespace {

MainWindow *g_mainWindowInstance = nullptr;
HWND g_lastClickHwnd = nullptr;
DWORD g_lastClickTime = 0;
POINT g_lastClickPt = {0, 0};

struct WindowDiscoveryData {
    QMap<DWORD, int> pidToSlot;
    HWND excludedMain = nullptr;
    HWND excludedLog = nullptr;
    QList<ActiveVideoWindow> found;
};

BOOL CALLBACK EnumVideoWindowsProc(HWND hwnd, LPARAM lParam) {
    auto *data = reinterpret_cast<WindowDiscoveryData *>(lParam);
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }
    if (hwnd == data->excludedMain || hwnd == data->excludedLog) {
        return TRUE;
    }
    if (GetWindow(hwnd, GW_OWNER) != nullptr) {
        return TRUE;
    }

    DWORD windowPid = 0;
    GetWindowThreadProcessId(hwnd, &windowPid);
    auto it = data->pidToSlot.constFind(windowPid);
    if (it == data->pidToSlot.constEnd()) {
        return TRUE;
    }

    wchar_t className[128] = {};
    if (GetClassNameW(hwnd, className, 128) > 0) {
        QString cls = QString::fromWCharArray(className);
        if (cls.startsWith(QStringLiteral("Qt"), Qt::CaseSensitive)) {
            return TRUE;
        }
    }

    RECT rect = {};
    if (!GetWindowRect(hwnd, &rect) || (rect.right - rect.left) < 50 || (rect.bottom - rect.top) < 50) {
        return TRUE;
    }

    ActiveVideoWindow info;
    info.slot = it.value();
    info.hwnd = reinterpret_cast<quintptr>(hwnd);
    data->found.append(info);
    return TRUE;
}

bool isPointInClientArea(HWND hwnd, POINT pt) {
    RECT clientRect = {};
    if (!GetClientRect(hwnd, &clientRect)) {
        return false;
    }
    POINT tl = {clientRect.left, clientRect.top};
    POINT br = {clientRect.right, clientRect.bottom};
    ClientToScreen(hwnd, &tl);
    ClientToScreen(hwnd, &br);
    return pt.x >= tl.x && pt.x < br.x && pt.y >= tl.y && pt.y < br.y;
}

LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && wParam == WM_LBUTTONDOWN && g_mainWindowInstance) {
        const auto *ms = reinterpret_cast<const MSLLHOOKSTRUCT *>(lParam);
        const POINT pt = ms->pt;
        HWND underCursor = WindowFromPoint(pt);
        HWND root = underCursor ? GetAncestor(underCursor, GA_ROOT) : nullptr;
        if (root && isPointInClientArea(root, pt)) {
            const DWORD now = GetTickCount();
            const DWORD dblTime = GetDoubleClickTime();
            const int maxDx = GetSystemMetrics(SM_CXDOUBLECLK);
            const int maxDy = GetSystemMetrics(SM_CYDOUBLECLK);

            if (root == g_lastClickHwnd &&
                (now - g_lastClickTime) <= dblTime &&
                std::abs(pt.x - g_lastClickPt.x) <= maxDx &&
                std::abs(pt.y - g_lastClickPt.y) <= maxDy) {
                g_lastClickHwnd = nullptr;
                g_lastClickTime = 0;
                const quintptr hwndVal = reinterpret_cast<quintptr>(root);
                QMetaObject::invokeMethod(
                    g_mainWindowInstance,
                    "toggleFocusForHwnd",
                    Qt::QueuedConnection,
                    Q_ARG(quintptr, hwndVal)
                );
            } else {
                g_lastClickHwnd = root;
                g_lastClickTime = now;
                g_lastClickPt = pt;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

} // namespace

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent) {
    g_mainWindowInstance = this;
    ensureSettingsFileExists();
    ensureDefaultAdminPassword();
    setupTray();
    setupUI();
    installMouseHook();

    m_windowMonitorTimer = new QTimer(this);
    connect(m_windowMonitorTimer, &QTimer::timeout, this, &MainWindow::pollVideoWindows);

    // Bonjour improves device discovery, but the server can also run without it.
    if (ensureBonjourServiceInstalled()) {
        startServer();
    } else {
        if (!m_quitting) {
            m_quitting = true;
            QTimer::singleShot(0, qApp, &QCoreApplication::quit);
        }
        return;
    }
}

MainWindow::~MainWindow() {
    m_quitting = true;
    uninstallMouseHook();
    if (g_mainWindowInstance == this) {
        g_mainWindowInstance = nullptr;
    }
    stopServer();
    if (m_workerJobHandle) {
        CloseHandle(static_cast<HANDLE>(m_workerJobHandle));
        m_workerJobHandle = nullptr;
    }
}

QString MainWindow::userArgumentsPath() const {
    QString appDataPath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return appDataPath + "/arguments.txt";
}

QString MainWindow::machineArgumentsPath() const {
    QString programDataPath =
        QProcessEnvironment::systemEnvironment().value("ProgramData");
    if (programDataPath.isEmpty()) {
        programDataPath = "C:/ProgramData";
    }
    return programDataPath + "/uxplay-windows/arguments.txt";
}

QString MainWindow::activeArgumentsPath() const {
    QString machinePath = machineArgumentsPath();
    if (QFile::exists(machinePath)) {
        return machinePath;
    }

    return userArgumentsPath();
}

QString MainWindow::expandEnvironmentVariables(const QString &content) const {
    QString expanded = content;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();

    for (const QString &key : env.keys()) {
        expanded.replace("%" + key + "%", env.value(key), Qt::CaseInsensitive);
    }

    return expanded;
}

void MainWindow::ensureSettingsFileExists() {
    if (QFile::exists(userArgumentsPath()) || QFile::exists(machineArgumentsPath())) {
        return;
    }

    QFileInfo info(userArgumentsPath());
    QDir().mkpath(info.absolutePath());

    QFile file(userArgumentsPath());
    if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QTextStream out(&file);
        out << "-n uxplay-windows -nh";
        file.close();
    }
}

QStringList MainWindow::getArgumentsFromFile() {
    const QString userPath = userArgumentsPath();
    const QString machinePath = machineArgumentsPath();
    const QString selectedPath = activeArgumentsPath();

    qInfo().noquote() << "[arguments] Machine file:"
                      << QDir::toNativeSeparators(machinePath)
                      << (QFile::exists(machinePath) ? "(found)" : "(not found)");
    qInfo().noquote() << "[arguments] User file:"
                      << QDir::toNativeSeparators(userPath)
                      << (QFile::exists(userPath) ? "(found)" : "(not found)");
    qInfo().noquote() << "[arguments] Reading:"
                      << QDir::toNativeSeparators(selectedPath);

    QFile file(selectedPath);
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QString content = expandEnvironmentVariables(QTextStream(&file).readAll().trimmed());
        file.close();
        return QProcess::splitCommand(content);
    }

    qWarning().noquote()
        << "[arguments] Unable to read the selected file; using built-in defaults.";
    return QStringList() << "-n" << "uxplay-windows" << "-nh";
}

void MainWindow::setupUI() {
    setWindowTitle("uxplay-windows");
    setWindowIcon(QApplication::windowIcon());
    setFixedSize(340, 520);

    auto *central = new QWidget(this);
    setCentralWidget(central);
    auto *layout = new QVBoxLayout(central);

    m_statusLabel = new QLabel("Initializing...", this);
    m_statusLabel->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_statusLabel);

    // Settings Login / Lock bar
    auto *lockRow = new QHBoxLayout();
    m_lockBtn = new QPushButton("Unlock Settings (Login)", this);
    connect(m_lockBtn, &QPushButton::clicked, this, &MainWindow::onToggleSettingsLock);
    lockRow->addWidget(m_lockBtn, 1);

    m_changePassBtn = new QPushButton("Change Password", this);
    connect(m_changePassBtn, &QPushButton::clicked, this, &MainWindow::onChangePassword);
    lockRow->addWidget(m_changePassBtn);
    layout->addLayout(lockRow);

    // AirPlay Server Name
    auto *nameLabel = new QLabel("AirPlay Name:", this);
    layout->addWidget(nameLabel);

    auto *nameRow = new QHBoxLayout();
    m_airplayNameEdit = new QLineEdit(this);
    m_airplayNameEdit->setPlaceholderText("uxplay-windows");
    m_airplayNameEdit->setText(currentAirplayName());
    connect(m_airplayNameEdit, &QLineEdit::returnPressed, this, &MainWindow::onApplyAirplayName);
    nameRow->addWidget(m_airplayNameEdit);

    m_applyNameBtn = new QPushButton("Apply", this);
    connect(m_applyNameBtn, &QPushButton::clicked, this, &MainWindow::onApplyAirplayName);
    nameRow->addWidget(m_applyNameBtn);
    layout->addLayout(nameRow);

    // Network Interface selector (isolate AirPlay to a specific Wi-Fi / Hotspot)
    auto *ifLabel = new QLabel("Network Interface (Isolate Hotspot/Wi-Fi):", this);
    layout->addWidget(ifLabel);

    m_interfaceCombo = new QComboBox(this);
    populateNetworkInterfaces();
    connect(m_interfaceCombo,
            QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onInterfaceChanged);
    layout->addWidget(m_interfaceCombo);

    // Multi-screen layout controls
    auto *layoutLabel = new QLabel("Screen Layout (Double-click video to focus):", this);
    layout->addWidget(layoutLabel);

    auto *layoutRow = new QHBoxLayout();
    m_focusScreenCombo = new QComboBox(this);
    syncFocusCombo();
    connect(m_focusScreenCombo,
            QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onFocusComboChanged);
    layoutRow->addWidget(m_focusScreenCombo, 1);

    m_gridBtn = new QPushButton("Grid", this);
    connect(m_gridBtn, &QPushButton::clicked, this, &MainWindow::onGridLayoutClicked);
    layoutRow->addWidget(m_gridBtn);

    m_retileBtn = new QPushButton("Re-tile", this);
    connect(m_retileBtn, &QPushButton::clicked, this, &MainWindow::onRetileClicked);
    layoutRow->addWidget(m_retileBtn);
    layout->addLayout(layoutRow);

    // Bluetooth Discovery Checkbox
    m_bleCheckbox = new QCheckBox("Enable Bluetooth Discovery", this);
    QSettings settings;
    m_bleCheckbox->setChecked(settings.value("ble_enabled", true).toBool());
    connect(m_bleCheckbox, &QCheckBox::toggled, this, &MainWindow::toggleBle);
    layout->addWidget(m_bleCheckbox);

    m_autostartCheckbox = new QCheckBox("Open uxplay-windows at login", this);
    m_autostartCheckbox->setChecked(isAutostartEnabled());
    connect(m_autostartCheckbox, &QCheckBox::toggled,
            this, &MainWindow::toggleAutostart);
    layout->addWidget(m_autostartCheckbox);

    // Force Fullscreen Checkbox
    m_fullscreenCheckbox = new QCheckBox("Force Fullscreen (must select renderer)", this);
    m_fullscreenCheckbox->setChecked(
        settings.value("force_fs_enabled", false).toBool()
    );
    connect(m_fullscreenCheckbox, &QCheckBox::toggled, this,
            &MainWindow::toggleForceFullscreen);
    layout->addWidget(m_fullscreenCheckbox);

    // Renderer dropdown
    m_rendererCombo = new QComboBox(this);
    m_rendererCombo->addItem("Video Renderer (Auto)", "auto");
    m_rendererCombo->addItem("D3D11", "d3d11");
    m_rendererCombo->addItem("D3D12", "d3d12");
    m_rendererCombo->addItem("Audio Only", "audio-only");

    {
        QString saved = settings.value("renderer_mode", "auto").toString();
        int idx = m_rendererCombo->findData(saved);
        if (idx >= 0) m_rendererCombo->setCurrentIndex(idx);
    }

    connect(m_rendererCombo,
            QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onRendererChanged);

    layout->addWidget(m_rendererCombo);


    m_settingsBtn = new QPushButton("Edit UxPlay Arguments (Advanced)", this);
    connect(m_settingsBtn, &QPushButton::clicked, this, &MainWindow::openSettingsFile);
    layout->addWidget(m_settingsBtn);

    m_listargsBtn = new QPushButton("List UxPlay arguments", this);
    connect(m_listargsBtn, &QPushButton::clicked, this, &MainWindow::openListArgsFile);
    layout->addWidget(m_listargsBtn);

    auto *logButton = new QPushButton("Open current log", this);
    connect(logButton, &QPushButton::clicked, this, &MainWindow::openCurrentLog);
    layout->addWidget(logButton);

    m_licenseBtn = new QPushButton("License Information", this);
    connect(m_licenseBtn, &QPushButton::clicked, this, &MainWindow::showLicense);
    layout->addWidget(m_licenseBtn);

    layout->addStretch();
    setSettingsUnlocked(false);
    updateStatus();
}

void MainWindow::ensureDefaultAdminPassword() {
    QSettings settings;
    if (settings.value("admin_password_hash").toString().isEmpty()) {
        saveAdminPassword(QStringLiteral("admin1234"));
    }
}

void MainWindow::saveAdminPassword(const QString &password) {
    QByteArray salt(16, '\0');
    for (int i = 0; i < salt.size(); ++i) {
        salt[i] = static_cast<char>(QRandomGenerator::global()->bounded(256));
    }
    const QByteArray saltHex = salt.toHex();
    const QByteArray hashHex = QCryptographicHash::hash(saltHex + ":" + password.toUtf8(),
                                                        QCryptographicHash::Sha256).toHex();
    QSettings settings;
    settings.setValue("admin_password_salt", QString::fromLatin1(saltHex));
    settings.setValue("admin_password_hash", QString::fromLatin1(hashHex));
    settings.sync();
}

bool MainWindow::verifyAdminPassword(const QString &password) const {
    QSettings settings;
    const QByteArray saltHex = settings.value("admin_password_salt").toString().toLatin1();
    const QByteArray expectedHash = settings.value("admin_password_hash").toString().toLatin1();
    if (saltHex.isEmpty() || expectedHash.isEmpty()) {
        return false;
    }
    const QByteArray actualHash = QCryptographicHash::hash(saltHex + ":" + password.toUtf8(),
                                                           QCryptographicHash::Sha256).toHex();
    return actualHash == expectedHash;
}

void MainWindow::setSettingsUnlocked(bool unlocked) {
    m_settingsUnlocked = unlocked;

    if (m_airplayNameEdit) m_airplayNameEdit->setEnabled(unlocked);
    if (m_applyNameBtn) m_applyNameBtn->setEnabled(unlocked);
    if (m_interfaceCombo) m_interfaceCombo->setEnabled(unlocked);
    if (m_bleCheckbox) m_bleCheckbox->setEnabled(unlocked);
    if (m_autostartCheckbox) m_autostartCheckbox->setEnabled(unlocked);
    if (m_fullscreenCheckbox) m_fullscreenCheckbox->setEnabled(unlocked);
    if (m_rendererCombo) m_rendererCombo->setEnabled(unlocked);
    if (m_settingsBtn) m_settingsBtn->setEnabled(unlocked);

    if (m_lockBtn) {
        m_lockBtn->setText(unlocked ? "Lock Settings" : "Unlock Settings (Login)");
    }
    if (m_changePassBtn) {
        m_changePassBtn->setVisible(unlocked);
    }
}

void MainWindow::onToggleSettingsLock() {
    if (m_settingsUnlocked) {
        setSettingsUnlocked(false);
        return;
    }

    bool ok = false;
    const QString input = QInputDialog::getText(
        this,
        "Admin Login",
        "Enter password to unlock settings:",
        QLineEdit::Password,
        QString(),
        &ok
    );
    if (!ok) {
        return;
    }

    if (verifyAdminPassword(input)) {
        setSettingsUnlocked(true);
    } else {
        QMessageBox::warning(this, "Login Failed", "Incorrect password.");
    }
}

void MainWindow::onChangePassword() {
    if (!m_settingsUnlocked) {
        return;
    }

    bool ok1 = false;
    const QString newPass = QInputDialog::getText(
        this,
        "Change Password",
        "Enter new password (at least 4 characters):",
        QLineEdit::Password,
        QString(),
        &ok1
    );
    if (!ok1) {
        return;
    }
    if (newPass.size() < 4) {
        QMessageBox::warning(this, "Change Password", "Password must be at least 4 characters.");
        return;
    }

    bool ok2 = false;
    const QString confirmPass = QInputDialog::getText(
        this,
        "Change Password",
        "Confirm new password:",
        QLineEdit::Password,
        QString(),
        &ok2
    );
    if (!ok2) {
        return;
    }
    if (newPass != confirmPass) {
        QMessageBox::warning(this, "Change Password", "Passwords do not match.");
        return;
    }

    saveAdminPassword(newPass);
    QMessageBox::information(this, "Change Password", "Admin password updated successfully.");
}

void MainWindow::openSettingsFile() {
    if (!m_settingsUnlocked) return;
    QString filePath = activeArgumentsPath();
    QDesktopServices::openUrl(QUrl::fromLocalFile(filePath));
    
    m_tray->showMessage("Settings", "Restart the app to apply new arguments.", 
                        QSystemTrayIcon::Information, 3000);
}

void MainWindow::openListArgsFile() {
    QString filePath = QApplication::applicationDirPath() + "/resources/uxplay_arguments_list.txt";
    QFile::setPermissions(filePath, QFile::ReadOwner | QFile::ReadGroup | QFile::ReadOther);
    QDesktopServices::openUrl(QUrl::fromLocalFile(filePath));
}

void MainWindow::openCurrentLog() {
    const QString path = qApp->property("sessionLogPath").toString();
    if (path.isEmpty()) {
        QMessageBox::warning(this, "Logging unavailable", "No session log is available.");
        return;
    }
    if (!m_logViewer) {
        m_logViewer = new LogViewer(path, this);
        m_logViewer->setAttribute(Qt::WA_DeleteOnClose);
    }
    m_logViewer->showNormal();
    m_logViewer->raise();
    m_logViewer->activateWindow();
}

void MainWindow::setupTray() {
    m_tray = new QSystemTrayIcon(this);
    QIcon trayIcon;
    QString icoPath = QApplication::applicationDirPath() + "/resources/icon.ico";
    trayIcon = QIcon(icoPath);
    if (trayIcon.isNull()) {
        trayIcon = QApplication::style()->standardIcon(QStyle::SP_MediaPlay);
    }
    m_tray->setIcon(trayIcon);
    m_tray->setToolTip("uxplay-windows");

    m_trayMenu = new QMenu(this);
    m_trayMenu->addAction("Open current log", this, &MainWindow::openCurrentLog);
    m_trayMenu->addAction("Quit", this, &MainWindow::quit);
    m_trayMenu->addAction("Restart", this, &MainWindow::restartApplication);

    m_tray->setContextMenu(m_trayMenu);
    
    connect(m_tray, &QSystemTrayIcon::activated, this, &MainWindow::onTrayActivated);
    m_tray->show();
}

void MainWindow::onTrayActivated(QSystemTrayIcon::ActivationReason reason) {
    if (reason == QSystemTrayIcon::Trigger) {
        isVisible() ? hide() : showNormal();
    }
}

void MainWindow::toggleBle(bool checked) {
    if (!m_settingsUnlocked) return;
    QSettings settings;
    
    if (settings.value("ble_enabled").toBool() == checked) {
        return;
    }

    settings.setValue("ble_enabled", checked);
    
    m_tray->showMessage("uxplay-windows", "Please restart the uxplay-windows to apply changes.\n(Right-click the Tray Icon)", 
                        QSystemTrayIcon::Information, 3000);
}

void MainWindow::toggleForceFullscreen(bool checked) {
    if (!m_settingsUnlocked) return;
    QSettings settings;
    if (settings.value("force_fs_enabled").toBool() == checked) {
        return;
    }

    settings.setValue("force_fs_enabled", checked);
    m_tray->showMessage("uxplay-windows", "Please restart the uxplay-windows to apply changes.\n(Right-click the Tray Icon)", 
                        QSystemTrayIcon::Information, 3000);
}

void MainWindow::onRendererChanged(int /*index*/) {
    if (!m_settingsUnlocked || !m_rendererCombo) return;

    QString mode = m_rendererCombo->currentData().toString();

    QSettings settings;
    QString saved = settings.value("renderer_mode", "auto").toString();
    if (saved == mode) return;

    settings.setValue("renderer_mode", mode);
    m_tray->showMessage("uxplay-windows", "Please restart the uxplay-windows to apply changes.\n(Right-click the Tray Icon)", 
                        QSystemTrayIcon::Information, 3000);
}

void MainWindow::onApplyAirplayName() {
    if (!m_settingsUnlocked || !m_airplayNameEdit) return;

    const QString name = m_airplayNameEdit->text().trimmed();
    if (name.isEmpty()) {
        QMessageBox::warning(this, "AirPlay Name", "Please enter a valid AirPlay name.");
        m_airplayNameEdit->setFocus();
        return;
    }

    QSettings settings;
    const QString previousName = settings.value("airplay_name").toString().trimmed();
    if (previousName == name) {
        m_tray->showMessage("uxplay-windows",
                            QStringLiteral("AirPlay name is already set to \"%1\".").arg(name),
                            QSystemTrayIcon::Information, 2500);
        return;
    }

    settings.setValue("airplay_name", name);
    settings.sync();

    m_tray->showMessage("uxplay-windows",
                        QStringLiteral("AirPlay name set to \"%1\". Restarting...").arg(name),
                        QSystemTrayIcon::Information, 2500);
    restartApplication();
}

QString MainWindow::currentAirplayName() const {
    QSettings settings;
    const QString saved = settings.value("airplay_name").toString().trimmed();
    if (!saved.isEmpty()) {
        return saved;
    }

    QFile file(activeArgumentsPath());
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QString content = expandEnvironmentVariables(QTextStream(&file).readAll().trimmed());
        file.close();
        const QStringList args = QProcess::splitCommand(content);
        for (int i = 0; i + 1 < args.size(); ++i) {
            if (args[i] == "-n") {
                const QString fromArgs = args[i + 1].trimmed();
                if (!fromArgs.isEmpty()) {
                    return fromArgs;
                }
            }
        }
    }

    return QStringLiteral("uxplay-windows");
}

QString MainWindow::machineUniqueMacForSlot(int screenIndex) const {
    QByteArray seed = QSysInfo::machineUniqueId();
    if (seed.isEmpty()) {
        seed = QSysInfo::machineHostName().toUtf8();
    } else {
        seed += "|" + QSysInfo::machineHostName().toUtf8();
    }
    const QByteArray digest = QCryptographicHash::hash(seed, QCryptographicHash::Sha256);

    // Locally-administered (bit 1 = 1), unicast (bit 0 = 0) MAC prefix unique to this PC.
    const unsigned char b0 = static_cast<unsigned char>((static_cast<unsigned char>(digest[0]) & 0xFE) | 0x02);
    const unsigned char b1 = static_cast<unsigned char>(digest[1]);
    const unsigned char b2 = static_cast<unsigned char>(digest[2]);
    const unsigned char b3 = static_cast<unsigned char>(digest[3]);
    const unsigned char b4 = static_cast<unsigned char>(digest[4]);
    const unsigned char b5 = static_cast<unsigned char>(screenIndex & 0xFF);

    return QStringLiteral("%1:%2:%3:%4:%5:%6")
        .arg(b0, 2, 16, QLatin1Char('0'))
        .arg(b1, 2, 16, QLatin1Char('0'))
        .arg(b2, 2, 16, QLatin1Char('0'))
        .arg(b3, 2, 16, QLatin1Char('0'))
        .arg(b4, 2, 16, QLatin1Char('0'))
        .arg(b5, 2, 16, QLatin1Char('0'));
}

void MainWindow::populateNetworkInterfaces() {
    if (!m_interfaceCombo) {
        return;
    }

    QSettings settings;
    const QString savedIf = settings.value("network_interface", "").toString();

    m_interfaceCombo->blockSignals(true);
    m_interfaceCombo->clear();
    m_interfaceCombo->addItem("All Interfaces (Default)", QString());

    const auto interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface &iface : interfaces) {
        const auto flags = iface.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp) ||
            !flags.testFlag(QNetworkInterface::IsRunning) ||
            flags.testFlag(QNetworkInterface::IsLoopBack)) {
            continue;
        }

        QString ipv4;
        for (const QNetworkAddressEntry &entry : iface.addressEntries()) {
            if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol) {
                ipv4 = entry.ip().toString();
                break;
            }
        }
        if (ipv4.isEmpty()) {
            continue;
        }

        const bool isHotspot = ipv4.startsWith("192.168.137.") ||
                               iface.humanReadableName().contains("Local Area Connection*", Qt::CaseInsensitive);
        const QString label = isHotspot
            ? QStringLiteral("%1 — %2 (Hotspot)").arg(iface.humanReadableName(), ipv4)
            : QStringLiteral("%1 — %2").arg(iface.humanReadableName(), ipv4);
        m_interfaceCombo->addItem(label, iface.name());
    }

    int idx = m_interfaceCombo->findData(savedIf);
    if (idx < 0 && !savedIf.isEmpty()) {
        m_interfaceCombo->addItem(QStringLiteral("%1 (Disconnected)").arg(savedIf), savedIf);
        idx = m_interfaceCombo->count() - 1;
    }
    m_interfaceCombo->setCurrentIndex(idx >= 0 ? idx : 0);
    m_interfaceCombo->blockSignals(false);
}

void MainWindow::onInterfaceChanged(int /*index*/) {
    if (!m_settingsUnlocked || !m_interfaceCombo) return;

    const QString ifaceName = m_interfaceCombo->currentData().toString();
    QSettings settings;
    if (settings.value("network_interface", "").toString() == ifaceName) {
        return;
    }

    settings.setValue("network_interface", ifaceName);
    settings.sync();

    m_tray->showMessage("uxplay-windows",
                        "Network interface updated. Restarting to apply...",
                        QSystemTrayIcon::Information, 2500);
    restartApplication();
}

bool MainWindow::applySelectedNetworkInterfaceEnv() {
    QSettings settings;
    const QString savedIf = settings.value("network_interface", "").toString().trimmed();
    if (savedIf.isEmpty()) {
        qunsetenv("UXPLAY_BIND_IP");
        qunsetenv("UXPLAY_BIND_IFINDEX");
        return false;
    }

    const QNetworkInterface iface = QNetworkInterface::interfaceFromName(savedIf);
    if (!iface.isValid() || !iface.flags().testFlag(QNetworkInterface::IsUp)) {
        qWarning().noquote() << "[network] Selected interface" << savedIf
                             << "is not active; falling back to all interfaces.";
        qunsetenv("UXPLAY_BIND_IP");
        qunsetenv("UXPLAY_BIND_IFINDEX");
        return false;
    }

    QString ipv4;
    for (const QNetworkAddressEntry &entry : iface.addressEntries()) {
        if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol) {
            ipv4 = entry.ip().toString();
            break;
        }
    }
    if (ipv4.isEmpty() || iface.index() <= 0) {
        qunsetenv("UXPLAY_BIND_IP");
        qunsetenv("UXPLAY_BIND_IFINDEX");
        return false;
    }

    qputenv("UXPLAY_BIND_IP", ipv4.toUtf8());
    qputenv("UXPLAY_BIND_IFINDEX", QByteArray::number(iface.index()));
    qInfo().noquote() << "[network] Pinned AirPlay to interface"
                      << iface.humanReadableName()
                      << "IP:" << ipv4
                      << "ifIndex:" << iface.index();
    return true;
}

void MainWindow::applyAirplayNameArgs(QStringList &args, int screenIndex) {
    QString rawName = m_airplayNameEdit ? m_airplayNameEdit->text().trimmed() : currentAirplayName();
    if (rawName.isEmpty()) {
        rawName = QStringLiteral("uxplay-windows");
    }

    QString expandedName = expandEnvironmentVariables(rawName).trimmed();
    if (expandedName.isEmpty()) {
        expandedName = QStringLiteral("uxplay-windows");
    }

    const QString effectiveName = (screenIndex > 1)
        ? QStringLiteral("%1 %2").arg(expandedName).arg(screenIndex)
        : expandedName;

    for (int i = 0; i < args.size();) {
        if (args[i] == "-n") {
            args.removeAt(i);
            if (i < args.size()) {
                args.removeAt(i);
            }
            continue;
        }
        ++i;
    }

    args << "-n" << effectiveName;

    // Assign a deterministic locally-administered MAC per slot so dynamic
    // background screens never collide with slot 1 or with each other.
    for (int i = 0; i < args.size();) {
        if (args[i] == "-m") {
            args.removeAt(i);
            if (i < args.size() && !args[i].startsWith("-")) {
                args.removeAt(i);
            }
            continue;
        }
        ++i;
    }
    const QString mac = machineUniqueMacForSlot(screenIndex);
    args << "-m" << mac;

    if (screenIndex == 1 && m_tray) {
        m_tray->setToolTip(QStringLiteral("uxplay-windows (%1)").arg(expandedName));
    }
}

void MainWindow::ensureWorkerJobObject() {
    if (m_workerJobHandle) {
        return;
    }

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        qWarning() << "Failed to create Windows Job Object for multi-screen workers.";
        return;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        qWarning() << "Failed to configure Windows Job Object limit flags.";
        CloseHandle(job);
        return;
    }

    m_workerJobHandle = job;
}

void MainWindow::assignProcessToJob(QProcess *process) {
    if (!process || !m_workerJobHandle) {
        return;
    }

    const qint64 pid = process->processId();
    if (pid <= 0) {
        return;
    }

    HANDLE hProc = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
    if (!hProc) {
        return;
    }

    AssignProcessToJobObject(static_cast<HANDLE>(m_workerJobHandle), hProc);
    CloseHandle(hProc);
}

static void stripPortsAndBleArgs(QStringList &args) {
    for (int i = 0; i < args.size();) {
        if (args[i] == "-ble") {
            args.removeAt(i);
            if (i < args.size() && !args[i].startsWith("-")) {
                args.removeAt(i);
            }
            continue;
        }
        if (args[i] == "-p") {
            args.removeAt(i);
            if (i < args.size() && !args[i].startsWith("-")) {
                const QString next = args[i];
                args.removeAt(i);
                if ((next == "tcp" || next == "udp") && i < args.size() && !args[i].startsWith("-")) {
                    args.removeAt(i);
                }
            }
            continue;
        }
        ++i;
    }
}

void MainWindow::startExtraWorkerSlot(int slot) {
    if (slot < 2 || slot > MaxSimultaneousScreens) {
        return;
    }
    if (m_extraWorkers.contains(slot)) {
        QProcess *existing = m_extraWorkers.value(slot);
        if (existing && existing->state() != QProcess::NotRunning) {
            return;
        }
        stopExtraWorkerSlot(slot);
    }

    ensureWorkerJobObject();
    const QString exePath = QApplication::applicationFilePath();

    QStringList workerArgs = m_baseWorkerArgs;
    stripPortsAndBleArgs(workerArgs);
    applyAirplayNameArgs(workerArgs, slot);

    QStringList launchArgs;
    launchArgs << "--worker" << workerArgs;

    auto *proc = new QProcess(this);
    proc->setProcessChannelMode(QProcess::MergedChannels);
    connect(proc, &QProcess::readyRead, this, [proc, slot]() {
        const QByteArray output = proc->readAll().trimmed();
        if (!output.isEmpty()) {
            qInfo().noquote() << QStringLiteral("[screen-%1]").arg(slot) << QString::fromUtf8(output);
        }
    });
    connect(proc, &QProcess::errorOccurred, this, [proc, slot](QProcess::ProcessError) {
        qWarning().noquote() << QStringLiteral("[screen-%1] worker error:").arg(slot) << proc->errorString();
    });

    proc->start(exePath, launchArgs);
    if (proc->waitForStarted(3000)) {
        assignProcessToJob(proc);
        m_extraWorkers.insert(slot, proc);
        qInfo().noquote() << QStringLiteral("[screen-%1] started background standby worker PID %2")
                                 .arg(slot)
                                 .arg(proc->processId());
    } else {
        qWarning().noquote() << QStringLiteral("[screen-%1] failed to start worker:").arg(slot)
                             << proc->errorString();
        proc->deleteLater();
    }
}

void MainWindow::stopExtraWorkerSlot(int slot) {
    QProcess *proc = m_extraWorkers.take(slot);
    if (!proc) return;
    proc->disconnect();
    if (proc->state() != QProcess::NotRunning) {
        proc->terminate();
        if (!proc->waitForFinished(500)) {
            proc->kill();
            proc->waitForFinished(200);
        }
    }
    delete proc;
}

void MainWindow::stopExtraWorkers() {
    const QList<int> slotsList = m_extraWorkers.keys();
    for (int slot : slotsList) {
        stopExtraWorkerSlot(slot);
    }
}

void MainWindow::updateStandbyWorkers() {
    if (!m_running || m_quitting) {
        return;
    }

    // Collect which slots currently have an active video window.
    QList<int> activeSlots;
    for (const auto &w : m_activeWindows) {
        if (!activeSlots.contains(w.slot)) {
            activeSlots.append(w.slot);
        }
    }

    // Clean up any crashed/stopped extra workers from the map.
    const QList<int> trackedSlots = m_extraWorkers.keys();
    for (int slot : trackedSlots) {
        QProcess *proc = m_extraWorkers.value(slot);
        if (!proc || proc->state() == QProcess::NotRunning) {
            stopExtraWorkerSlot(slot);
        }
    }

    // Count currently available (free/idle) slots across slot 1 + running extra workers.
    QList<int> freeExtraSlots;
    bool slot1Free = !activeSlots.contains(1);
    int freeCount = slot1Free ? 1 : 0;

    for (auto it = m_extraWorkers.constBegin(); it != m_extraWorkers.constEnd(); ++it) {
        if (!activeSlots.contains(it.key())) {
            freeExtraSlots.append(it.key());
            ++freeCount;
        }
    }

    // Always keep 1 free standby slot ready in the background whenever at least
    // 1 device is connected (up to MaxSimultaneousScreens).
    if (freeCount == 0) {
        for (int slot = 2; slot <= MaxSimultaneousScreens; ++slot) {
            if (!m_extraWorkers.contains(slot)) {
                startExtraWorkerSlot(slot);
                break;
            }
        }
    } else if (freeCount > 1 && !freeExtraSlots.isEmpty()) {
        // Trim excess idle background workers (highest slot first), keeping 1 free slot.
        std::sort(freeExtraSlots.begin(), freeExtraSlots.end(), std::greater<int>());
        for (int slot : freeExtraSlots) {
            if (freeCount <= 1) {
                break;
            }
            qInfo().noquote() << QStringLiteral("[screen-%1] stopping excess idle background worker").arg(slot);
            stopExtraWorkerSlot(slot);
            --freeCount;
        }
    }
}

void MainWindow::applyAntiFreezeArgs(QStringList &args) {
    // Always close the video window on disconnect and reset after 5s of silence
    // instead of leaving a frozen frame open.
    for (int i = 0; i < args.size();) {
        if (args[i] == "-nc") {
            args.removeAt(i);
            if (i < args.size() && args[i] == "no") {
                args.removeAt(i);
            }
            continue;
        }
        if (args[i] == "-nofreeze") {
            args.removeAt(i);
            continue;
        }
        if (args[i] == "-reset") {
            args.removeAt(i);
            if (i < args.size() && !args[i].startsWith("-")) {
                args.removeAt(i);
            }
            continue;
        }
        ++i;
    }

    args << "-nofreeze" << "-reset" << "5";
}

void MainWindow::installMouseHook() {
    if (m_mouseHookHandle) {
        return;
    }
    HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, GetModuleHandleW(nullptr), 0);
    if (!hook) {
        qWarning() << "Failed to install low-level mouse hook for video double-click focus.";
        return;
    }
    m_mouseHookHandle = hook;
}

void MainWindow::uninstallMouseHook() {
    if (!m_mouseHookHandle) {
        return;
    }
    UnhookWindowsHookEx(static_cast<HHOOK>(m_mouseHookHandle));
    m_mouseHookHandle = nullptr;
}

void MainWindow::syncFocusCombo() {
    if (!m_focusScreenCombo) {
        return;
    }

    m_focusScreenCombo->blockSignals(true);
    m_focusScreenCombo->clear();
    m_focusScreenCombo->addItem("Auto Grid (All Equal)", 0);
    for (const auto &w : m_activeWindows) {
        const QString label = QStringLiteral("Focus: Screen %1 (Live)").arg(w.slot);
        m_focusScreenCombo->addItem(label, w.slot);
    }

    int idx = m_focusScreenCombo->findData(m_focusedSlot);
    if (idx < 0) {
        idx = 0;
        m_focusedSlot = 0;
    }
    m_focusScreenCombo->setCurrentIndex(idx);
    m_focusScreenCombo->blockSignals(false);
}

void MainWindow::onFocusComboChanged(int /*index*/) {
    if (!m_focusScreenCombo) return;
    m_focusedSlot = m_focusScreenCombo->currentData().toInt();
    tileActiveWindows();
}

void MainWindow::onGridLayoutClicked() {
    m_focusedSlot = 0;
    syncFocusCombo();
    tileActiveWindows();
}

void MainWindow::onRetileClicked() {
    pollVideoWindows();
    tileActiveWindows();
}

void MainWindow::toggleFocusForHwnd(quintptr hwndValue) {
    int clickedSlot = 0;
    for (const auto &w : m_activeWindows) {
        if (w.hwnd == hwndValue) {
            clickedSlot = w.slot;
            break;
        }
    }
    if (clickedSlot == 0) {
        return;
    }

    if (m_activeWindows.size() <= 1) {
        return;
    }

    m_focusedSlot = (m_focusedSlot == clickedSlot) ? 0 : clickedSlot;
    syncFocusCombo();
    tileActiveWindows();
}

static void positionVideoWindow(HWND hwnd, int x, int y, int w, int h) {
    if (!IsWindow(hwnd)) return;
    if (IsZoomed(hwnd) || IsIconic(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
    }
    SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

void MainWindow::tileActiveWindows() {
    const int count = m_activeWindows.size();
    if (count == 0) {
        return;
    }

    // Do not fight Force Fullscreen mode when explicitly enabled for single-screen use.
    if (count == 1 && m_fullscreenCheckbox && m_fullscreenCheckbox->isChecked()) {
        return;
    }

    RECT workArea = {};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0)) {
        return;
    }

    const int X0 = workArea.left;
    const int Y0 = workArea.top;
    const int W = workArea.right - workArea.left;
    const int H = workArea.bottom - workArea.top;
    if (W <= 0 || H <= 0) {
        return;
    }

    if (count == 1) {
        positionVideoWindow(reinterpret_cast<HWND>(m_activeWindows[0].hwnd), X0, Y0, W, H);
        return;
    }

    // Check if m_focusedSlot is currently among the active windows.
    int focusedIdx = -1;
    if (m_focusedSlot > 0) {
        for (int i = 0; i < count; ++i) {
            if (m_activeWindows[i].slot == m_focusedSlot) {
                focusedIdx = i;
                break;
            }
        }
    }

    if (focusedIdx >= 0) {
        // Focus (Spotlight) mode: large screen on top (~75%), remaining screens horizontally along bottom (~25%).
        const int topH = (H * 75) / 100;
        const int bottomH = H - topH;

        HWND focusHwnd = reinterpret_cast<HWND>(m_activeWindows[focusedIdx].hwnd);
        positionVideoWindow(focusHwnd, X0, Y0, W, topH);

        QList<HWND> others;
        others.reserve(count - 1);
        for (int i = 0; i < count; ++i) {
            if (i != focusedIdx) {
                others.append(reinterpret_cast<HWND>(m_activeWindows[i].hwnd));
            }
        }

        const int otherCount = others.size();
        const int eachW = W / otherCount;
        for (int i = 0; i < otherCount; ++i) {
            const int x = X0 + i * eachW;
            const int w = (i == otherCount - 1) ? (X0 + W - x) : eachW;
            positionVideoWindow(others[i], x, Y0 + topH, w, bottomH);
        }
        return;
    }

    // Grid mode: evenly divide primary monitor work area.
    int cols = 1;
    if (count == 2) cols = 2;
    else if (count <= 4) cols = 2;
    else if (count <= 6) cols = 3;
    else cols = 4;
    const int rows = (count + cols - 1) / cols;
    const int cellH = H / rows;

    for (int i = 0; i < count; ++i) {
        const int r = i / cols;
        const int c = i % cols;
        const int itemsInRow = (r == rows - 1) ? (count - r * cols) : cols;
        const int rowCellW = W / itemsInRow;
        const int x = X0 + c * rowCellW;
        const int w = (c == itemsInRow - 1) ? (X0 + W - x) : rowCellW;
        const int y = Y0 + r * cellH;
        const int h = (r == rows - 1) ? (Y0 + H - y) : cellH;

        positionVideoWindow(reinterpret_cast<HWND>(m_activeWindows[i].hwnd), x, y, w, h);
    }
}

void MainWindow::pollVideoWindows() {
    if (!m_running) {
        return;
    }

    WindowDiscoveryData data;
    data.pidToSlot.insert(GetCurrentProcessId(), 1);
    for (auto it = m_extraWorkers.constBegin(); it != m_extraWorkers.constEnd(); ++it) {
        QProcess *proc = it.value();
        if (proc && proc->state() == QProcess::Running) {
            const qint64 pid = proc->processId();
            if (pid > 0) {
                data.pidToSlot.insert(static_cast<DWORD>(pid), it.key());
            }
        }
    }
    data.excludedMain = reinterpret_cast<HWND>(this->winId());
    if (m_logViewer) {
        data.excludedLog = reinterpret_cast<HWND>(m_logViewer->winId());
    }

    EnumWindows(EnumVideoWindowsProc, reinterpret_cast<LPARAM>(&data));

    std::sort(data.found.begin(), data.found.end(),
              [](const ActiveVideoWindow &a, const ActiveVideoWindow &b) {
                  if (a.slot != b.slot) return a.slot < b.slot;
                  return a.hwnd < b.hwnd;
              });

    // Update titles for discovered windows.
    const QString baseName = expandEnvironmentVariables(currentAirplayName()).trimmed();
    for (const auto &w : data.found) {
        HWND hwnd = reinterpret_cast<HWND>(w.hwnd);
        const QString desiredTitle = (w.slot > 1)
            ? QStringLiteral("%1 %2 — Double-click to Focus/Grid").arg(baseName).arg(w.slot)
            : QStringLiteral("%1 — Double-click to Focus/Grid").arg(baseName);
        wchar_t currentTitle[256] = {};
        GetWindowTextW(hwnd, currentTitle, 256);
        if (QString::fromWCharArray(currentTitle) != desiredTitle) {
            SetWindowTextW(hwnd, reinterpret_cast<const wchar_t *>(desiredTitle.utf16()));
        }
    }

    bool changed = (data.found.size() != m_activeWindows.size());
    if (!changed) {
        for (int i = 0; i < data.found.size(); ++i) {
            if (data.found[i].slot != m_activeWindows[i].slot ||
                data.found[i].hwnd != m_activeWindows[i].hwnd) {
                changed = true;
                break;
            }
        }
    }

    if (!changed) {
        return;
    }

    m_activeWindows = data.found;

    // Automatically spawn or trim background multi-screen standby receivers.
    updateStandbyWorkers();

    // If the currently focused screen disconnected, automatically return to Grid mode.
    if (m_focusedSlot > 0) {
        bool focusedStillActive = false;
        for (const auto &w : m_activeWindows) {
            if (w.slot == m_focusedSlot) {
                focusedStillActive = true;
                break;
            }
        }
        if (!focusedStillActive) {
            m_focusedSlot = 0;
        }
    }

    syncFocusCombo();
    updateStatus();
    tileActiveWindows();
}

void MainWindow::applyRendererAndFullscreenArgs(QStringList &args) {
    while (true) {
        int idx = args.indexOf("-fs");
        if (idx < 0) break;
        args.removeAt(idx);
    }
    if (m_fullscreenCheckbox && m_fullscreenCheckbox->isChecked()) {
        args << "-fs";
    }

    QString mode = "auto";
    if (m_rendererCombo) {
        mode = m_rendererCombo->currentData().toString();
    }

    if (mode == "auto") {
        return;
    }

    // An explicitly selected GUI renderer overrides any -vs option from the
    // arguments file. In Auto mode, keep the file's -vs option unchanged.
    for (int i = 0; i < args.size();) {
        if (args[i] == "-vs") {
            args.removeAt(i);
            if (i < args.size()) {
                args.removeAt(i);
            }
            continue;
        }
        ++i;
    }

    if (mode == "d3d11") {
        args << "-vs" << "d3d11videosink";
    } else if (mode == "d3d12") {
        args << "-vs" << "d3d12videosink";
    } else if (mode == "audio-only") {
        args << "-vs" << "0";
    }
}

void MainWindow::startServer() {
    if (m_worker && m_worker->isRunning()) return;

    QString appData = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(appData);
    
    QStringList args = getArgumentsFromFile();
    
    int bleIdx = args.indexOf("-ble");
    if (bleIdx != -1) {
        args.removeAt(bleIdx);
        if (bleIdx < args.size() && !args[bleIdx].startsWith("-")) {
            args.removeAt(bleIdx);
        }
    }

    const bool interfacePinned = applySelectedNetworkInterfaceEnv();

    applyAntiFreezeArgs(args);
    applyRendererAndFullscreenArgs(args);
    m_baseWorkerArgs = args;
    applyAirplayNameArgs(args, 1);

    // Only add -ble and start beacon if checkbox is checked AND not pinned to a
    // specific network interface (BLE broadcasts across Wi-Fi networks/hotspots).
    if (!m_bleCheckbox) return;
    if (m_bleCheckbox->isChecked() && !interfacePinned) {
        QString bleFilePath = QDir::toNativeSeparators(appData + "/uxplay_status.ble");
        args << "-ble" << bleFilePath;
        startBluetoothBeacon
    (bleFilePath);
    } else {
        if (interfacePinned && m_bleCheckbox->isChecked()) {
            qInfo("[network] Bluetooth LE discovery paused while pinned to a specific network interface.");
        }
        stopBluetoothBeacon();
    }

    m_worker = new AirPlayWorker(this);
    m_worker->setArgs(args);

    connect(m_worker, &AirPlayWorker::started, this, &MainWindow::onAirplayStarted);
    connect(m_worker, &AirPlayWorker::stopped, this, &MainWindow::onAirplayStopped);
    connect(m_worker, &AirPlayWorker::errorOccurred, this, &MainWindow::onAirplayError);
    connect(m_worker, &AirPlayWorker::finished, m_worker.data(), &QObject::deleteLater);

    m_worker->start();
}

void MainWindow::stopServer() {
    if (m_windowMonitorTimer) {
        m_windowMonitorTimer->stop();
    }
    m_activeWindows.clear();
    stopExtraWorkers();
    stopBluetoothBeacon();
    if (m_worker) {
        m_worker->disconnect();
        if (m_worker->isRunning()) {
            QMetaObject::invokeMethod(m_worker.data(), &AirPlayWorker::stopAirplay, Qt::QueuedConnection);
            if (!m_worker->wait(1000)) {
                m_worker->terminate();
            }
        }
        m_worker = nullptr;
    }
    m_running = false;
    updateStatus();
}


void MainWindow::onAirplayStarted() {
    m_running = true;
    updateStatus();

    qInfo("AirPlay server started.");

    if (m_windowMonitorTimer && !m_windowMonitorTimer->isActive()) {
        m_windowMonitorTimer->start(400);
    }
}

void MainWindow::onAirplayStopped() {
    m_running = false;
    updateStatus();
    
    if (!m_quitting) {
        qDebug() << "Session ended, restarting server to stay ready...";
        QTimer::singleShot(1000, this, &MainWindow::startServer);
    }
}

void MainWindow::onAirplayError(const QString &message) {
    qCritical().noquote() << message;
    m_tray->showMessage("uxplay-windows", message, QSystemTrayIcon::Warning, 3000);
}

void MainWindow::toggleAutostart(bool checked) {
    if (!m_settingsUnlocked) return;
    setAutostart(checked);
    updateStatus();
}

bool MainWindow::isAutostartEnabled() const {
    QSettings reg("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run", QSettings::NativeFormat);
    return reg.contains("uxplay-windows");
}

void MainWindow::setAutostart(bool enabled) {
    QSettings reg("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run", QSettings::NativeFormat);
    if (enabled) {
        QString path = QDir::toNativeSeparators(QApplication::applicationFilePath());
        reg.setValue("uxplay-windows", "\"" + path + "\"");
    } else {
        reg.remove("uxplay-windows");
    }
}

void MainWindow::startBluetoothBeacon(const QString &path) {
    if (m_beacon && m_beacon->state() != QProcess::NotRunning)
        return;

    QString exe = QApplication::applicationDirPath() + "/uxplay-bluetooth-beacon.exe";
    if (!QFile::exists(exe)) {
        qDebug() << "uxplay-bluetooth-beacon.exe not found";
        return;
    }

    m_beacon = new QProcess(this);
    m_beaconOutput.clear();
    m_beacon->setProcessChannelMode(QProcess::MergedChannels);

    connect(m_beacon, &QProcess::readyRead, this, [this]() {
        forwardBluetoothOutput();
    });
    connect(m_beacon, &QProcess::finished, this, [this](int, QProcess::ExitStatus) {
        forwardBluetoothOutput(true);
    });
    connect(m_beacon, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        qWarning().noquote() << "Bluetooth beacon:" << m_beacon->errorString();
    });

    // Pass the explicit path to the beacon file
    m_beacon->start(exe, {"--path", path});
    qDebug() << "Beacon process started watching:" << path;
}

void MainWindow::forwardBluetoothOutput(bool finished) {
    // Reads can split lines or UTF-8 characters. Reassemble each line before
    // writing so diagnostics from another source cannot land inside it.
    m_beaconOutput += m_beacon->readAll();
    qsizetype newline;
    while ((newline = m_beaconOutput.indexOf('\n')) >= 0) {
        _write(_fileno(stdout), m_beaconOutput.constData(), unsigned(newline + 1));
        m_beaconOutput.remove(0, newline + 1);
    }
    if (finished && !m_beaconOutput.isEmpty()) {
        m_beaconOutput += '\n';
        _write(_fileno(stdout), m_beaconOutput.constData(), unsigned(m_beaconOutput.size()));
        m_beaconOutput.clear();
    }
}

void MainWindow::stopBluetoothBeacon() {
    if (!m_beacon) return;
    
    qDebug() << "Stopping beacon process";
    if (m_beacon->state() != QProcess::NotRunning) {
        m_beacon->terminate();
        if (!m_beacon->waitForFinished(500)) {
            qDebug() << "Beacon didn't terminate, killing";
            m_beacon->kill();
            m_beacon->waitForFinished(100);
        }
    }
    
    delete m_beacon;
    m_beacon = nullptr;
    qDebug() << "Beacon stopped and cleaned up";
}

void MainWindow::showLicense() {
    QString path = QApplication::applicationDirPath() + "/LICENSE.rtf";
    if (QFile::exists(path)) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    } else qDebug() << "License file not found:" << path;
}

void MainWindow::quit() {
    m_quitting = true;
    stopServer();
    QApplication::quit();
}

void MainWindow::closeEvent(QCloseEvent *event) {
    if (!m_quitting) {
        setSettingsUnlocked(false);
        hide();
        event->ignore();
    } else {
        event->accept();
    }
}

void MainWindow::hideEvent(QHideEvent *event) {
    setSettingsUnlocked(false);
    QMainWindow::hideEvent(event);
}

void MainWindow::updateStatus() {
    QString status;
    if (m_running) {
        const int liveCount = m_activeWindows.size();
        if (liveCount > 0) {
            status = QStringLiteral("UxPlay running (%1 screen%2 live)")
                         .arg(liveCount)
                         .arg(liveCount > 1 ? "s" : "");
        } else {
            status = QStringLiteral("UxPlay running (Multi-screen ready)");
        }
    } else {
        status = QStringLiteral("UxPlay server stopped");
    }
    m_statusLabel->setText(status);
    m_autostartCheckbox->setChecked(isAutostartEnabled());
}

bool MainWindow::isWindowsServicePresent(const std::wstring& serviceName) const {
    SC_HANDLE hSCM = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!hSCM) return false;

    SC_HANDLE hSvc = OpenServiceW(hSCM, serviceName.c_str(), SERVICE_QUERY_STATUS);
    if (!hSvc) {
        DWORD err = GetLastError();
        CloseServiceHandle(hSCM);
        return err != ERROR_SERVICE_DOES_NOT_EXIST;
    }

    CloseServiceHandle(hSvc);
    CloseServiceHandle(hSCM);
    return true;
}

bool MainWindow::ensureBonjourServiceInstalled() {
    const std::wstring serviceName = L"Bonjour Service";

    if (isWindowsServicePresent(serviceName)) {
        return true;
    }

    int choice = QMessageBox::question(
        this,
        "Bonjour Service Not Installed",
        "Bonjour Service is not installed. Installing it is recommended for "
        "reliable AirPlay device discovery (mDNS).\n\n"
        "Do you want to install it now?",
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::Yes
    );

    if (choice != QMessageBox::Yes) {
        QMessageBox::warning(
            this,
            "Continuing Without Bonjour",
            "You can continue without Bonjour, but the following conditions "
            "must be met:\n\n"
            "1. Both devices must be connected to the same local network.\n"
            "2. Bluetooth must be enabled on both devices.\n"
            "3. Bluetooth Discovery must remain enabled in uxplay-windows.\n\n"
            "Without Bonjour, your devices may still be unable to find each other."
        );
        return true;
    }

    QMessageBox::information(
        this,
        "Installing Bonjour Service",
        "Starting installation of 'Bonjour Service'. Follow any UAC prompt."
    );

    int rc = mdns::MdnsResponder::install();

    // Re-check after install to be safe.
    if (rc == 0 && isWindowsServicePresent(serviceName)) {
        QMessageBox::information(
            this,
            "Installation Complete",
            "Bonjour Service installed successfully.\nThe application will restart."
        );
        restartApplication();
        return false; // do not start server in this instance
    }

    QMessageBox::critical(
        this,
        "Installation Failed",
        "Failed to install 'Bonjour Service'.\n\n"
        "The application will now exit."
    );
    return false;
}

void MainWindow::restartApplication() {
    m_quitting = true;
    stopServer();

    // Let main() release the single-instance pipe before starting the
    // replacement process. Starting it here would make it mistake this
    // still-running process for the instance it should activate.
    QTimer::singleShot(0, qApp, []() {
        QCoreApplication::exit(MainWindow::RestartExitCode);
    });
}
