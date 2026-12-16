#include "ImageLibraryDialog.h"

#include "src/core/AppPaths.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QHBoxLayout>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPixmap>
#include <QPushButton>
#include <QVBoxLayout>
#include <QIcon>
#include <algorithm>

namespace {

constexpr int kPathRole = Qt::UserRole + 1;
constexpr int kSizeRole = Qt::UserRole + 2; // 模板截取分辨率 QSize

constexpr int kThumbWidth = 96;
constexpr int kThumbHeight = 96;

// 与 vision::templateSidecarPath 保持同一规则：同目录下 benchmark/<baseName>.json
QSize loadSidecarCaptureSize(const QString& imagePath)
{
    const QFileInfo fi(imagePath);
    const QString sidecarPath = fi.absolutePath() + "/benchmark/" + fi.completeBaseName() + ".json";
    QFile file(sidecarPath);
    if (!file.open(QIODevice::ReadOnly)) return QSize();
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) return QSize();
    const QJsonObject obj = doc.object();
    const int w = obj.value("captureWidth").toInt(-1);
    const int h = obj.value("captureHeight").toInt(-1);
    if (w <= 0 || h <= 0) return QSize();
    return QSize(w, h);
}

// 用 QImageReader 直接按缩略图尺寸解码，避免把大图整张读进内存再缩放
QPixmap loadThumbnail(const QString& path)
{
    QImageReader reader(path);
    reader.setAutoTransform(true);
    const QSize orig = reader.size();
    if (orig.isValid()
        && (orig.width() > kThumbWidth || orig.height() > kThumbHeight)) {
        reader.setScaledSize(orig.scaled(kThumbWidth, kThumbHeight, Qt::KeepAspectRatio));
    }
    const QImage img = reader.read();
    if (img.isNull()) return QPixmap();
    return QPixmap::fromImage(img);
}

} // namespace

ImageLibraryDialog::ImageLibraryDialog(QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("从本地资源选择模板图片"));
    resize(820, 560);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(8);

    auto* hint = new QLabel(
        QStringLiteral("从 本地资源库 选择模板图片；双击或选中后点「使用该图片」，再点任务窗口的「保存」生效。"),
        this);
    hint->setStyleSheet(QStringLiteral("color:#6b7280;"));
    hint->setWordWrap(true);
    root->addWidget(hint);

    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(QStringLiteral("搜索图片名称"));
    m_search->setClearButtonEnabled(true);
    root->addWidget(m_search);

    auto* body = new QHBoxLayout();
    body->setSpacing(10);
    root->addLayout(body, 1);

    m_list = new QListWidget(this);
    m_list->setViewMode(QListView::IconMode);
    m_list->setIconSize(QSize(kThumbWidth, kThumbHeight));
    m_list->setGridSize(QSize(140, 132));
    m_list->setResizeMode(QListView::Adjust);
    m_list->setMovement(QListView::Static);
    m_list->setWordWrap(true);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setUniformItemSizes(true);
    body->addWidget(m_list, 3);

    // 右侧：预览 + 名称/尺寸信息
    auto* right = new QVBoxLayout();
    right->setSpacing(6);

    m_preview = new QLabel(this);
    m_preview->setMinimumSize(260, 260);
    m_preview->setAlignment(Qt::AlignCenter);
    m_preview->setStyleSheet(QStringLiteral(
        "QLabel { border: 1px solid #cbd5e1; border-radius: 4px; background: #0f172a; }"));
    m_preview->setText(QStringLiteral("请选择左侧图片"));
    right->addWidget(m_preview, 1);

    m_nameLabel = new QLabel(QStringLiteral("未选择"), this);
    m_nameLabel->setStyleSheet(QStringLiteral("font-weight: bold;"));
    m_nameLabel->setWordWrap(true);
    right->addWidget(m_nameLabel);

    m_metaLabel = new QLabel(QString(), this);
    m_metaLabel->setStyleSheet(QStringLiteral("color:#6b7280;"));
    m_metaLabel->setWordWrap(true);
    right->addWidget(m_metaLabel);

    body->addLayout(right, 2);

    auto* bottom = new QHBoxLayout();
    m_countLabel = new QLabel(this);
    m_countLabel->setStyleSheet(QStringLiteral("color:#6b7280;"));
    bottom->addWidget(m_countLabel);
    bottom->addStretch(1);

    m_okBtn = new QPushButton(QStringLiteral("使用该图片"), this);
    m_okBtn->setDefault(true);
    m_okBtn->setEnabled(false);
    auto* cancelBtn = new QPushButton(QStringLiteral("取消"), this);
    bottom->addWidget(m_okBtn);
    bottom->addWidget(cancelBtn);
    root->addLayout(bottom);

    connect(m_search, &QLineEdit::textChanged, this, [this](const QString& t) { applyFilter(t); });
    connect(m_list, &QListWidget::currentItemChanged, this,
            [this](QListWidgetItem* current, QListWidgetItem*) { onCurrentItemChanged(current); });
    connect(m_list, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem* item) {
                if (!item || item->isHidden()) return;
                m_list->setCurrentItem(item);
                acceptCurrent();
            });
    connect(m_okBtn, &QPushButton::clicked, this, [this]() { acceptCurrent(); });
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);

    loadImages();
    onCurrentItemChanged(m_list->currentItem());
}

void ImageLibraryDialog::loadImages()
{
    m_list->clear();

    const QString rootDir = AppPaths::instance().screenshotPath();
    QStringList paths;
    QDirIterator it(rootDir,
                    QStringList{QStringLiteral("*.png"), QStringLiteral("*.jpg"),
                                QStringLiteral("*.jpeg"), QStringLiteral("*.bmp"),
                                QStringLiteral("*.webp")},
                    QDir::Files | QDir::Readable,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = QFileInfo(it.next()).absoluteFilePath();
        // benchmark 子目录只放侧载 json；即使未来出现图片也不进候选
        if (path.contains(QStringLiteral("/benchmark/"), Qt::CaseInsensitive)) continue;
        paths.append(path);
    }
    std::sort(paths.begin(), paths.end(), [](const QString& a, const QString& b) {
        return QFileInfo(a).fileName().compare(QFileInfo(b).fileName(), Qt::CaseInsensitive) < 0;
    });

    for (const QString& path : paths) {
        const QFileInfo fi(path);
        const QPixmap thumb = loadThumbnail(path);
        if (thumb.isNull()) continue;
        const QSize captureSize = loadSidecarCaptureSize(path);

        auto* item = new QListWidgetItem(m_list);
        item->setText(fi.fileName());
        item->setIcon(QIcon(thumb));
        item->setData(kPathRole, path);
        item->setData(kSizeRole, captureSize);
        item->setToolTip(path);
        // 名称/路径/尺寸参与搜索
        item->setData(Qt::UserRole + 3,
                      QStringLiteral("%1 %2").arg(fi.fileName(), fi.completeBaseName()));
        item->setTextAlignment(Qt::AlignHCenter | Qt::AlignTop);
    }

    if (m_list->count() > 0) {
        m_list->setCurrentRow(0);
    }
    applyFilter(m_search->text());
}

void ImageLibraryDialog::applyFilter(const QString& text)
{
    const QString query = text.trimmed();
    int visible = 0;
    for (int i = 0; i < m_list->count(); ++i) {
        QListWidgetItem* item = m_list->item(i);
        const bool hit = query.isEmpty()
                         || item->data(Qt::UserRole + 3).toString().contains(query, Qt::CaseInsensitive);
        item->setHidden(!hit);
        if (hit) ++visible;
    }
    m_countLabel->setText(QStringLiteral("共 %1 张（当前显示 %2 张）").arg(m_list->count()).arg(visible));

    // 当前选中项被过滤掉时清空预览，避免确认一个搜索不可见的图片
    if (QListWidgetItem* cur = m_list->currentItem()) {
        if (cur->isHidden()) {
            m_list->setCurrentItem(nullptr);
        }
    }
}

void ImageLibraryDialog::onCurrentItemChanged(QListWidgetItem* current)
{
    if (!current || current->isHidden()) {
        m_selectedCaptureSize = QSize();
        m_preview->setPixmap(QPixmap());
        m_preview->setText(QStringLiteral("请选择左侧图片"));
        m_nameLabel->setText(QStringLiteral("未选择"));
        m_metaLabel->clear();
        m_okBtn->setEnabled(false);
        return;
    }

    const QString path = current->data(kPathRole).toString();
    const QPixmap pixmap(path);
    m_okBtn->setEnabled(!pixmap.isNull());
    if (pixmap.isNull()) {
        m_preview->setPixmap(QPixmap());
        m_preview->setText(QStringLiteral("图片加载失败"));
        m_nameLabel->setText(current->text());
        m_metaLabel->setText(path);
        return;
    }

    m_selectedCaptureSize = current->data(kSizeRole).toSize();
    m_preview->setPixmap(pixmap.scaled(QSize(320, 320),
                                       Qt::KeepAspectRatio,
                                       Qt::SmoothTransformation));
    m_nameLabel->setText(current->text());

    QString meta = QStringLiteral("图像尺寸: %1 x %2").arg(pixmap.width()).arg(pixmap.height());
    if (m_selectedCaptureSize.isValid()
        && m_selectedCaptureSize.width() > 0 && m_selectedCaptureSize.height() > 0) {
        meta += QStringLiteral("\n模板截取分辨率: %1 x %2")
                    .arg(m_selectedCaptureSize.width()).arg(m_selectedCaptureSize.height());
    } else {
        meta += QStringLiteral("\n模板截取分辨率: 未记录（按默认 1920x1080 基准匹配）");
    }
    m_metaLabel->setText(meta);
}

void ImageLibraryDialog::acceptCurrent()
{
    QListWidgetItem* cur = m_list->currentItem();
    if (!cur || cur->isHidden()) return;
    if (!m_okBtn->isEnabled()) return;
    accept();
}

QString ImageLibraryDialog::selectedImagePath() const
{
    QListWidgetItem* cur = m_list->currentItem();
    if (!cur || cur->isHidden()) return QString();
    return cur->data(kPathRole).toString();
}

QSize ImageLibraryDialog::selectedCaptureSize() const
{
    return m_selectedCaptureSize;
}
