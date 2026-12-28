//
// Created by CZY on 2025/10/15.
//

// You may need to build the project (run Qt uic code generator) to get "ui_SettingDialog.h" resolved

#include "settingdialog.h"

#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFileDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPixmap>
#include <QSaveFile>
#include <QSpinBox>
#include <QVBoxLayout>

#include "src/core/AppPaths.h"
#include "src/core/AppVersion.h"
#include "src/core/Logger.h"
#include "src/core/ProfileStore.h"
#include "src/core/SettingManager.h"
#include "src/core/UpdateChecker.h"
#include "src/engine/TaskRunner.h"
#include "ui_SettingDialog.h"

namespace {

QSpinBox *makeIntSpin(QWidget *parent, int min, int max, int step)
{
    auto *spin = new QSpinBox(parent);
    spin->setRange(min, max);
    spin->setSingleStep(step);
    return spin;
}

QDoubleSpinBox *makeDoubleSpin(QWidget *parent, double min, double max, double step, int decimals)
{
    auto *spin = new QDoubleSpinBox(parent);
    spin->setDecimals(decimals);
    spin->setRange(min, max);
    spin->setSingleStep(step);
    return spin;
}

// 分组卡片：白底圆角 + 标题 + 一句引擎说明
QFrame *makeCard(const QString &title, const QString &subtitle)
{
    auto *card = new QFrame;
    card->setObjectName(QStringLiteral("recognitionCard"));
    auto *layout = new QVBoxLayout(card);
    layout->setContentsMargins(16, 14, 16, 14);
    layout->setSpacing(10);

    auto *titleLabel = new QLabel(title);
    titleLabel->setObjectName(QStringLiteral("cardTitle"));
    layout->addWidget(titleLabel);

    if (!subtitle.isEmpty()) {
        auto *subLabel = new QLabel(subtitle);
        subLabel->setObjectName(QStringLiteral("cardSubtitle"));
        subLabel->setWordWrap(true);
        layout->addWidget(subLabel);
    }
    return card;
}

// 参数行：左侧为参数名 + 解释，右侧为控件；同一卡片内除首行外上方加分隔线
void addParamRow(QFrame *card, const QString &name, const QString &desc,
                 QWidget *control, bool first)
{
    auto *layout = static_cast<QVBoxLayout *>(card->layout());
    if (!first) {
        auto *divider = new QFrame;
        divider->setObjectName(QStringLiteral("paramDivider"));
        divider->setFixedHeight(1);
        layout->addWidget(divider);
    }

    auto *row = new QWidget;
    row->setObjectName(QStringLiteral("paramRow"));
    auto *rowLayout = new QHBoxLayout(row);
    rowLayout->setContentsMargins(0, 0, 0, 0);
    rowLayout->setSpacing(16);

    auto *textLayout = new QVBoxLayout;
    textLayout->setContentsMargins(0, 0, 0, 0);
    textLayout->setSpacing(2);
    auto *nameLabel = new QLabel(name);
    nameLabel->setObjectName(QStringLiteral("paramName"));
    auto *descLabel = new QLabel(desc);
    descLabel->setObjectName(QStringLiteral("paramDesc"));
    descLabel->setWordWrap(true);
    textLayout->addWidget(nameLabel);
    textLayout->addWidget(descLabel);

    rowLayout->addLayout(textLayout, 1);
    if (control) {
        control->setFixedWidth(148);
        rowLayout->addWidget(control, 0, Qt::AlignVCenter);
    }
    layout->addWidget(row);
}

} // namespace


SettingDialog::SettingDialog(QWidget *parent) :
    QDialog(parent), ui(new Ui::SettingDialog) {
    ui->setupUi(this);

    // 左侧导航与右侧内容页联动
    connect(ui->navList, &QListWidget::currentRowChanged,
            ui->stack, &QStackedWidget::setCurrentIndex);
    ui->navList->setCurrentRow(0);

    buildRecognitionPage();
    initSetting();

    // 所有数字输入框与下拉框禁用鼠标滚轮改值，防止滚动页面时误改配置
    const auto spinBoxes = findChildren<QAbstractSpinBox *>();
    for (QAbstractSpinBox *spin : spinBoxes) {
        spin->installEventFilter(this);
    }
    const auto comboBoxes = findChildren<QComboBox *>();
    for (QComboBox *combo : comboBoxes) {
        combo->installEventFilter(this);
    }

    // 关于页：Logo、版本信息与链接
    QPixmap logo(QStringLiteral(":/img/logo.jpg"));
    if (!logo.isNull()) {
        ui->logoLabel->setPixmap(
            logo.scaled(116, 116, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }
    ui->versionLabel->setText(QStringLiteral("当前版本：v%1").arg(QStringLiteral(APP_VERSION)));
    ui->githubLink->setOpenExternalLinks(true);
    ui->githubLink->setCursor(Qt::PointingHandCursor);
    ui->githubLink->setToolTip("点击在浏览器中打开项目主页");
    // setOpenExternalLinks(false) 让 linkActivated 信号在本进程内触发，而非打开浏览器
    ui->checkUpdateLink->setCursor(Qt::PointingHandCursor);
    ui->checkUpdateLink->setToolTip("立即向 Gitee 查询最新发行版");
    connect(ui->checkUpdateLink, &QLabel::linkActivated, this, [this]() {
        // notifyOnNoUpdate=true：无论结果如何都弹窗提示用户
        UpdateChecker::instance().checkAsync(true);
    });

    // 连接信号槽
    connect(ui->btnSave, &QToolButton::clicked, this, &SettingDialog::onSaveClicked);
    connect(ui->btnCancel, &QToolButton::clicked, this, &SettingDialog::onCancelClicked);
    connect(ui->configExportBtn, &QToolButton::clicked, this, &SettingDialog::onConfigExportClicked);
    connect(ui->configImportBtn, &QToolButton::clicked, this, &SettingDialog::onConfigImportClicked);
}

SettingDialog::~SettingDialog() {
    delete ui;
}

bool SettingDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::Wheel
        && (qobject_cast<QAbstractSpinBox *>(watched) || qobject_cast<QComboBox *>(watched))) {
        // 直接吞掉，不让滚轮修改数值或选项
        event->ignore();
        return true;
    }
    return QDialog::eventFilter(watched, event);
}

void SettingDialog::buildRecognitionPage()
{
    QVBoxLayout *contentLayout = ui->recognitionContentLayout;

    // OpenCV 识别
    QFrame *opencvCard = makeCard(
        QStringLiteral("OpenCV 识别"),
        QStringLiteral("基于模板图片的灰度匹配，适合图标、按钮等画面像素稳定的元素。"
                       "颜色校验容差仅在步骤开启颜色校验时生效。"));
    m_opencvColorHueTol = makeIntSpin(opencvCard, 0, 179, 5);
    m_opencvColorSatTol = makeIntSpin(opencvCard, 0, 255, 5);
    m_opencvColorValTol = makeIntSpin(opencvCard, 0, 255, 5);
    addParamRow(opencvCard,
                QStringLiteral("色相容差 (H)"),
                QStringLiteral("HSV 颜色校验中色相通道允许的平均值偏差，范围 0-179。"
                               "调大对偏色更宽容，调小校验更严格。"),
                m_opencvColorHueTol, true);
    addParamRow(opencvCard,
                QStringLiteral("饱和度容差 (S)"),
                QStringLiteral("饱和度通道允许的平均值偏差，范围 0-255。"
                               "调大允许颜色更淡或更灰的差异。"),
                m_opencvColorSatTol, false);
    addParamRow(opencvCard,
                QStringLiteral("明度容差 (V)"),
                QStringLiteral("明度通道允许的平均值偏差，范围 0-255。"
                               "调大允许亮度差异，如高亮或阴影。"),
                m_opencvColorValTol, false);
    contentLayout->addWidget(opencvCard);

    // YOLO 识别
    QFrame *yoloCard = makeCard(
        QStringLiteral("YOLO 识别"),
        QStringLiteral("基于 onmyoji-yolo-v5 的目标检测，适合按钮、弹窗、战斗标记等位置不固定的元素。"));
    m_yoloNmsThreshold = makeDoubleSpin(yoloCard, 0.05, 1.0, 0.05, 2);
    addParamRow(yoloCard,
                QStringLiteral("重叠框合并阈值 (NMS IoU)"),
                QStringLiteral("同类检测框之间的重叠度超过该值时只保留置信度最高的一个，范围 0.05-1.0。"
                               "调大保留更多相邻目标，调小去重更激进。"),
                m_yoloNmsThreshold, true);
    contentLayout->addWidget(yoloCard);

    // OCR 识别
    QFrame *ocrCard = makeCard(
        QStringLiteral("OCR 识别"),
        QStringLiteral("基于 PP-OCRv6 的文字识别，适合读取文案和数值；以下参数对所有方案全局生效。"));
    m_ocrMaxSideLen = makeIntSpin(ocrCard, 0, 8000, 100);
    m_ocrMaxSideLen->setSpecialValueText(QStringLiteral("不限制"));
    m_ocrBoxScoreThresh = makeDoubleSpin(ocrCard, 0.05, 1.0, 0.05, 2);
    m_ocrBoxThresh = makeDoubleSpin(ocrCard, 0.05, 1.0, 0.05, 2);
    m_ocrUnclipRatio = makeDoubleSpin(ocrCard, 1.0, 3.0, 0.1, 1);
    addParamRow(ocrCard,
                QStringLiteral("最大边长"),
                QStringLiteral("推理前把图像最长边限制在该值以内，0 表示不限制、不缩放。"
                               "调小可提速但小字会变糊，调大更适合小区域裁剪图。"),
                m_ocrMaxSideLen, true);
    addParamRow(ocrCard,
                QStringLiteral("文本框置信度阈值"),
                QStringLiteral("文字检测框的置信度下限，范围 0.05-1.0，低于它的文本框会被直接丢弃。"
                               "注意：高于方案传入的阈值时会覆盖方案阈值。"),
                m_ocrBoxScoreThresh, false);
    addParamRow(ocrCard,
                QStringLiteral("文本检测阈值"),
                QStringLiteral("文字检测阶段的像素二值化阈值，范围 0.05-1.0。"
                               "调低更能检出暗淡文字但易引入噪点，调高更严格、易漏检。"),
                m_ocrBoxThresh, false);
    addParamRow(ocrCard,
                QStringLiteral("文本框扩边比例"),
                QStringLiteral("检测框向外扩展的比例，范围 1.0-3.0。"
                               "调大文本框更宽松，可避免切到文字边缘；过大会框入邻近内容。"),
                m_ocrUnclipRatio, false);
    contentLayout->addWidget(ocrCard);

    // 识别失败处理
    QFrame *guardCard = makeCard(
        QStringLiteral("识别失败处理"),
        QStringLiteral("统一控制所有方案在识别点击失败时的兜底动作。"));
    m_globalAutoCancelCollab = new QCheckBox(QStringLiteral("全局开启"), guardCard);
    m_globalAutoCancelCollab->setToolTip(
        QStringLiteral("开启后任务运行期间所有识别点击失败时自动扫协作邀请弹窗并关闭后重试一次"
                       "（影响全部方案与步骤，步骤内勾选仍可单独生效）"));
    addParamRow(guardCard,
                QStringLiteral("自动协作关闭"),
                QStringLiteral("任务运行期间所有识别点击失败时，自动扫描协作邀请弹窗并关闭后重试一次"
                               "（影响全部方案与步骤，步骤内单独勾选仍可生效）。"),
                m_globalAutoCancelCollab, true);
    contentLayout->addWidget(guardCard);

    contentLayout->addStretch(1);
}

void SettingDialog::initSetting() const
{
    ui->mouseControlMode->addItem("直线移动", "LINEAR");
    ui->mouseControlMode->addItem("贝塞尔曲线", "BEZIER");
    ui->mouseControlMode->addItem("S形曲线", "S_CURVE");
    ui->mouseControlMode->addItem("随机漫步", "RANDOM_WALK");

    ui->screenshotMode->addItem("PrintWindow", "PrintWindow");
    ui->screenshotMode->addItem("DirectX截图", "DirectX截图");

    ui->mouseClickMode->addItem("PostMessage", "PostMessage");
    ui->mouseClickMode->addItem("InputMouse", "InputMouse");
    ui->mouseClickMode->addItem("Hook点击", "Hook");

    //初始化值
    ui->mouseControlMode->setCurrentText(SETTING_CONFIG.getMouseControlMode());
    ui->mouseSpeed->setValue(SETTING_CONFIG.getMouseSpeed());
    ui->screenshotMode->setCurrentText(SETTING_CONFIG.getScreenshotMode());
    ui->mouseClickMode->setCurrentText(SETTING_CONFIG.getMouseClickMode());
    ui->persistScreenshot->setChecked(SETTING_CONFIG.getPersistScreenshot());
    m_globalAutoCancelCollab->setChecked(SETTING_CONFIG.getGlobalAutoCancelCollab());

    // OpenCV 参数
    m_opencvColorHueTol->setValue(SETTING_CONFIG.getOpencvColorHueTol());
    m_opencvColorSatTol->setValue(SETTING_CONFIG.getOpencvColorSatTol());
    m_opencvColorValTol->setValue(SETTING_CONFIG.getOpencvColorValTol());

    // YOLO 参数
    m_yoloNmsThreshold->setValue(SETTING_CONFIG.getYoloNmsThreshold());

    // OCR 参数
    m_ocrMaxSideLen->setValue(SETTING_CONFIG.getOcrMaxSideLen());
    m_ocrBoxScoreThresh->setValue(SETTING_CONFIG.getOcrBoxScoreThresh());
    m_ocrBoxThresh->setValue(SETTING_CONFIG.getOcrBoxThresh());
    m_ocrUnclipRatio->setValue(SETTING_CONFIG.getOcrUnclipRatio());

    // 根据配置值设置当前选项
    QString currentMouseMode = SETTING_CONFIG.getMouseControlMode();
    int mouseModeIndex = ui->mouseControlMode->findData(currentMouseMode);
    if (mouseModeIndex >= 0) {
        ui->mouseControlMode->setCurrentIndex(mouseModeIndex);
    } else {
        // 如果配置值不在选项中，使用默认值
        ui->mouseControlMode->setCurrentIndex(1); // 默认贝塞尔曲线
        qWarning() << "未找到匹配的鼠标控制模式:" << currentMouseMode << "，使用默认值";
    }

    // 设置鼠标速度
    ui->mouseSpeed->setValue(SETTING_CONFIG.getMouseSpeed());

    // 设置截图模式
    QString currentScreenshotMode = SETTING_CONFIG.getScreenshotMode();
    int screenshotIndex = ui->screenshotMode->findData(currentScreenshotMode);
    if (screenshotIndex >= 0) {
        ui->screenshotMode->setCurrentIndex(screenshotIndex);
    } else {
        // 如果配置值不在选项中，使用默认值
        ui->screenshotMode->setCurrentIndex(0); // 默认PrintWindow
        qWarning() << "未找到匹配的截图模式:" << currentScreenshotMode << "，使用默认值";
    }

    // 设置鼠标点击模式
    QString currentMouseClickMode = SETTING_CONFIG.getMouseClickMode();
    int mouseClickModeIndex = ui->mouseClickMode->findData(currentMouseClickMode);
    if (mouseClickModeIndex >= 0) {
        ui->mouseClickMode->setCurrentIndex(mouseClickModeIndex);
    } else {
        // 如果配置值不在选项中，使用默认值
        ui->mouseClickMode->setCurrentIndex(0); // 默认PostMessage
        qWarning() << "未找到匹配的鼠标点击模式:" << currentMouseClickMode << "，使用默认值";
    }
}

void SettingDialog::onSaveClicked()
{
    // 获取当前界面值
    QString mouseMode = ui->mouseControlMode->currentData().toString();
    int mouseSpeed = ui->mouseSpeed->value();
    QString screenshotMode = ui->screenshotMode->currentData().toString();
    QString mouseClickMode = ui->mouseClickMode->currentData().toString();
    bool persistScreenshot = ui->persistScreenshot->isChecked();
    bool globalAutoCancelCollab = m_globalAutoCancelCollab->isChecked();
    int opencvColorHueTol = m_opencvColorHueTol->value();
    int opencvColorSatTol = m_opencvColorSatTol->value();
    int opencvColorValTol = m_opencvColorValTol->value();
    double yoloNmsThreshold = m_yoloNmsThreshold->value();
    int ocrMaxSideLen = m_ocrMaxSideLen->value();
    double ocrBoxScoreThresh = m_ocrBoxScoreThresh->value();
    double ocrBoxThresh = m_ocrBoxThresh->value();
    double ocrUnclipRatio = m_ocrUnclipRatio->value();

    // 验证数据
    if (mouseSpeed < 1 || mouseSpeed > 10) {
        QMessageBox::warning(this, "输入错误", "鼠标速度必须在1-10之间");
        ui->navList->setCurrentRow(3);
        ui->mouseSpeed->setFocus();
        return;
    }

    // 创建配置对象
    QJsonObject config;
    config["mouseControlMode"] = mouseMode;
    config["mouseSpeed"] = mouseSpeed;
    config["screenshotMode"] = screenshotMode;
    config["mouseClickMode"] = mouseClickMode;
    config["persistScreenshot"] = persistScreenshot;
    config["globalAutoCancelCollab"] = globalAutoCancelCollab;
    config["opencvColorHueTol"] = opencvColorHueTol;
    config["opencvColorSatTol"] = opencvColorSatTol;
    config["opencvColorValTol"] = opencvColorValTol;
    config["yoloNmsThreshold"] = yoloNmsThreshold;
    config["ocrMaxSideLen"] = ocrMaxSideLen;
    config["ocrBoxScoreThresh"] = ocrBoxScoreThresh;
    config["ocrBoxThresh"] = ocrBoxThresh;
    config["ocrUnclipRatio"] = ocrUnclipRatio;

    // 保存到文件
    if (saveConfigToFile(config)) {
        // 重新加载全局配置
        if (SETTING_CONFIG.reloadConfig()) {
            // 应用设置到系统
            applySettings();

            QMessageBox::information(this, "成功", "设置已保存并应用");
            accept(); // 关闭对话框
        } else {
            QMessageBox::critical(this, "错误", "配置重新加载失败，请重启程序");
        }
    } else {
        QMessageBox::critical(this, "保存失败", "无法保存配置文件");
    }
}

bool SettingDialog::saveConfigToFile(const QJsonObject& config)
{
    // 统一走 AppPaths：带 8.3 短路径转换，中文安装路径下与其它资源路径行为一致
    QString configPath = AppPaths::instance().settingPath();

    // 确保目录存在
    QDir configDir = QFileInfo(configPath).absoluteDir();
    if (!configDir.exists()) {
        if (!configDir.mkpath(".")) {
            qWarning() << "无法创建配置目录:" << configDir.absolutePath();
            return false;
        }
    }

    // QSaveFile 原子写入：先写临时文件，commit() 时刷盘并原子替换，
    // 避免写一半进程被杀/断电导致 setting.json 损坏。
    QSaveFile configFile(configPath);
    if (!configFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
        qWarning() << "无法打开配置文件进行写入:" << configPath;
        return false;
    }

    QJsonDocument configDoc(config);
    qint64 bytesWritten = configFile.write(configDoc.toJson(QJsonDocument::Indented));

    if (bytesWritten <= 0 || !configFile.commit()) {
        qWarning() << "配置文件写入失败:" << configPath;
        return false;
    }

    qInfo() << "配置文件保存成功:" << configPath;
    return true;
}

void SettingDialog::applySettings()
{
    // 获取最新配置值
    QString mouseMode = SETTING_CONFIG.getMouseControlMode();
    int mouseSpeed = SETTING_CONFIG.getMouseSpeed();
    QString screenshotMode = SETTING_CONFIG.getScreenshotMode();

    qDebug() << "应用新设置:"
             << "鼠标模式=" << mouseMode
             << "鼠标速度=" << mouseSpeed
             << "截图模式=" << screenshotMode;

    // 这里可以添加应用设置到系统的逻辑
    // 例如：通知其他模块配置已更新

    // 发出全局信号通知配置变更
    // emit settingsChanged();

    // 调用其他模块的配置更新方法
    // MouseSimulator::getInstance().updateConfig();
    // ScreenshotManager::getInstance().updateConfig();
}

void SettingDialog::onCancelClicked()
{
    reject(); // 关闭对话框
}

void SettingDialog::onConfigExportClicked()
{
    // 任务运行中方案配置可能被脚本写入，禁止导出避免导出中间状态
    if (TaskRunner::isAnyRunning()) {
        QMessageBox::information(this, QStringLiteral("导出配置"),
                                 QStringLiteral("任务运行中，请先停止任务再导出配置"));
        return;
    }

    const QString defaultName = QStringLiteral("onmyoji-config-%1.json")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
    const QString target = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出配置"),
        QDir::homePath() + QStringLiteral("/") + defaultName,
        QStringLiteral("JSON 配置 (*.json)"));
    if (target.isEmpty()) {
        return; // 用户取消
    }

    const QString error = exportConfigToFile(target);
    if (error.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("导出配置"),
                                 QStringLiteral("配置已导出到：\n%1").arg(target));
    } else {
        QMessageBox::warning(this, QStringLiteral("导出配置"), error);
        Logger::log(QStringLiteral("配置导出失败: %1").arg(error));
    }
}

void SettingDialog::onConfigImportClicked()
{
    if (TaskRunner::isAnyRunning()) {
        QMessageBox::information(this, QStringLiteral("导入配置"),
                                 QStringLiteral("任务运行中，请先停止任务再导入配置"));
        return;
    }

    const QString source = QFileDialog::getOpenFileName(
        this, QStringLiteral("导入配置"), QDir::homePath(),
        QStringLiteral("JSON 配置 (*.json);;所有文件 (*)"));
    if (source.isEmpty()) {
        return; // 用户取消
    }

    // 导入会整体替换现有方案，二次确认防止误操作
    const QMessageBox::StandardButton btn = QMessageBox::question(
        this, QStringLiteral("导入配置"),
        QStringLiteral("导入将用文件中的方案【整体替换】当前全部方案，\n"
                       "原配置会自动备份为 config.json.bak。\n确定继续吗？"),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (btn != QMessageBox::Yes) {
        return;
    }

    const QString error = importConfigFromFile(source);
    if (!error.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("导入配置"), error);
        Logger::log(QStringLiteral("配置导入失败: %1").arg(error));
        return;
    }

    // 通知主窗口刷新方案列表与表单
    emit configImported();
    QMessageBox::information(this, QStringLiteral("导入配置"),
                             QStringLiteral("配置导入成功，方案列表已刷新。"));
}