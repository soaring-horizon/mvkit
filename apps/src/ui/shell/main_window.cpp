// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"

#include <QActionGroup>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QDockWidget>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QProgressDialog>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QShowEvent>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStatusBar>
#include <QStyle>
#include <QStylePainter>
#include <QStyledItemDelegate>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTime>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QUndoStack>
#include <QVBoxLayout>
#include <algorithm>
#include <future>
#include <stdexcept>

#include "io/project_io.hpp"
#include "model/input_data.hpp"
#include "model/workflow_ports.hpp"
#include "operators/operator_registry.hpp"
#include "ui/dialogs/sample_projects.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/style/appearance.hpp"
#include "ui/style/operator_icons.hpp"
#include "ui/style/window_chrome.hpp"
#include "ui/views/image_view.hpp"
#include "ui/views/model_view.hpp"
#include "ui/views/workflow_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "ui/widgets/loading_task.hpp"
#include "ui/widgets/node_view_dock.hpp"
#include "ui/widgets/responsive_widgets.hpp"
#include "ui/widgets/source_choice.hpp"
#include "ui/widgets/studio_controls.hpp"

namespace workbench {
namespace {
// Library presets share the persisted algorithm identity.
constexpr int inputModeRole = Qt::UserRole + 1;

class OperatorSectionDelegate final : public QStyledItemDelegate {
 public:
  using QStyledItemDelegate::QStyledItemDelegate;

  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override {
    if (index.parent().isValid() || index.data(Qt::UserRole).isValid()) {
      QStyledItemDelegate::paint(painter, option, index);
      return;
    }
    QStyleOptionViewItem section(option);
    initStyleOption(&section, index);
    auto* style = section.widget->style();
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing);
    painter->setRenderHint(QPainter::TextAntialiasing);
    painter->setPen(Qt::NoPen);
    painter->setBrush(index.data(Qt::BackgroundRole).value<QBrush>());
    painter->drawRoundedRect(section.rect.adjusted(0, 2, 0, -2), 4, 4);
    section.icon.paint(painter, style->subElementRect(QStyle::SE_ItemViewItemDecoration, &section,
                                                      section.widget));
    const auto text = style->subElementRect(QStyle::SE_ItemViewItemText, &section, section.widget);
    painter->setFont(section.font);
    painter->setPen(index.data(Qt::ForegroundRole).value<QBrush>().color());
    painter->drawText(text, Qt::AlignLeft | Qt::AlignVCenter,
                      section.fontMetrics.elidedText(section.text, Qt::ElideRight, text.width()));
    painter->restore();
  }
};

// Internal drag stays inside Studio: retaining the press owner also handles
// fast drags across dock boundaries without relying on an OS/OLE drag loop.
class OperatorLibrary final : public QTreeWidget {
 public:
  OperatorLibrary(WorkflowView* target, QWidget* parent,
                  std::function<void(QPointF)> createMultiView)
      : QTreeWidget(parent), target_(target), createMultiView_(std::move(createMultiView)) {
    setItemDelegate(new OperatorSectionDelegate(this));
  }

  void refreshSections() {
    const bool dark = palette().color(QPalette::Window).lightness() < 128;
    auto font = this->font();
    font.setPointSizeF(std::max(10.0, font.pointSizeF()));
    font.setWeight(QFont::DemiBold);
    for (int i = 0; i < topLevelItemCount(); ++i) {
      auto* group = topLevelItem(i);
      group->setFont(0, font);
      group->setForeground(0, QColor(dark ? "#d2ddeb" : "#3c4b61"));
      group->setBackground(0, QColor(dark ? "#2a3342" : "#edf1f6"));
    }
  }

 protected:
  void changeEvent(QEvent* event) override {
    QTreeWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange)
      refreshSections();
  }

  void mousePressEvent(QMouseEvent* event) override {
    QTreeWidget::mousePressEvent(event);
    auto* item = itemAt(event->pos());
    tool_ = event->button() == Qt::LeftButton && item && item->data(0, Qt::UserRole).isValid()
                ? item->data(0, Qt::UserRole).toInt()
                : -1;
    multiView_ = tool_ == int(Algorithm::ImageInput) && item->data(0, inputModeRole).toBool();
    press_ = event->globalPos();
    if (ghost_) ghost_->hide();
    dragging_ = false;
  }

  void mouseMoveEvent(QMouseEvent* event) override {
    if (!dragEnabled() || tool_ < 0 || !(event->buttons() & Qt::LeftButton)) {
      QTreeWidget::mouseMoveEvent(event);
      return;
    }
    if (!dragging_ &&
        (event->globalPos() - press_).manhattanLength() < QApplication::startDragDistance())
      return;
    dragging_ = true;
    if (!ghost_) {
      ghost_ = new QLabel(window());
      ghost_->setAttribute(Qt::WA_TransparentForMouseEvents);
      ghost_->setStyleSheet(
          "background:#6876de;color:white;border-radius:5px;padding:8px "
          "14px;");
    }
    ghost_->setText(multiView_ ? QStringLiteral("多视输入")
                               : operatorDefinition(static_cast<Algorithm>(tool_)).name);
    ghost_->adjustSize();
    ghost_->move(window()->mapFromGlobal(event->globalPos()) + QPoint(14, 14));
    ghost_->show();
    ghost_->raise();
    event->accept();
  }

  void mouseReleaseEvent(QMouseEvent* event) override {
    if (!dragging_) {
      tool_ = -1;
      QTreeWidget::mouseReleaseEvent(event);
      return;
    }
    const int tool = tool_;
    dragging_ = false;
    tool_ = -1;
    ghost_->hide();
    setState(NoState);
    const auto point = target_->viewport()->mapFromGlobal(event->globalPos());
    if (target_->isVisible() && target_->isEnabled() &&
        target_->viewport()->rect().contains(point)) {
      if (multiView_)
        createMultiView_(target_->mapToScene(point));
      else
        emit target_->nodeAdded(tool, target_->mapToScene(point));
    }
    event->accept();
  }

  void keyPressEvent(QKeyEvent* event) override {
    if (event->key() == Qt::Key_Escape && dragging_) {
      dragging_ = false;
      tool_ = -1;
      if (ghost_) ghost_->hide();
      setState(NoState);
      event->accept();
      return;
    }
    QTreeWidget::keyPressEvent(event);
  }

 private:
  WorkflowView* target_;
  std::function<void(QPointF)> createMultiView_;
  bool multiView_ = false;
  QLabel* ghost_ = nullptr;
  QPoint press_;
  int tool_ = -1;
  bool dragging_ = false;
};

class OutputNodeChoice final : public QComboBox {
 public:
  explicit OutputNodeChoice(QWidget* parent) : QComboBox(parent) {
    connect(this, &QComboBox::currentTextChanged, this, [this](const QString& label) {
      setToolTip(label + QStringLiteral("\n选择流程运行及导出的结果节点"));
      updateGeometry();
    });
  }

  QSize sizeHint() const override {
    return {widthForLabel(currentText()), QComboBox::sizeHint().height()};
  }

  QSize minimumSizeHint() const override {
    auto size = sizeHint();
    size.setWidth(qMin(size.width(), widthForLabel(QStringLiteral("输出 · 结构光解码"))));
    return size;
  }

 protected:
  void paintEvent(QPaintEvent*) override {
    QStyleOptionComboBox option;
    initStyleOption(&option);
    QStylePainter painter(this);
    painter.drawComplexControl(QStyle::CC_ComboBox, option);
    option.currentText =
        fontMetrics().elidedText(option.currentText, Qt::ElideRight, qMax(0, labelWidth(option)));
    painter.drawControl(QStyle::CE_ComboBoxLabel, option);
  }

 private:
  int labelWidth(const QStyleOptionComboBox& option) const {
    const QRect field =
        style()->subControlRect(QStyle::CC_ComboBox, &option, QStyle::SC_ComboBoxEditField, this);
    return field.width() -
           2 * (style()->pixelMetric(QStyle::PM_FocusFrameHMargin, &option, this) + 1);
  }

  int widthForLabel(const QString& text) const {
    QStyleOptionComboBox option;
    initStyleOption(&option);
    option.rect.setWidth(256);
    return fontMetrics().horizontalAdvance(text) + option.rect.width() - labelWidth(option);
  }
};

QLabel* wrappingLabel(QWidget* parent) {
  auto* l = new QLabel(parent);
  l->setWordWrap(true);
  l->setTextInteractionFlags(Qt::TextSelectableByMouse);
  return l;
}

QTableWidget* table(QWidget* parent, const QStringList& heads) {
  auto* t = new QTableWidget(0, heads.size(), parent);
  t->setHorizontalHeaderLabels(heads);
  t->setEditTriggers(QAbstractItemView::NoEditTriggers);
  t->setSelectionBehavior(QAbstractItemView::SelectRows);
  t->setSelectionMode(QAbstractItemView::SingleSelection);
  t->setAlternatingRowColors(true);
  t->verticalHeader()->hide();
  t->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  t->setShowGrid(false);
  return t;
}

void cell(QTableWidget* t, int r, int c, const QString& value) {
  t->setItem(r, c, new QTableWidgetItem(value));
}

void showCalibrationDetails(QTableWidget* table, const Result& result, bool marks) {
  const QSignalBlocker block(table);
  table->setSortingEnabled(false);
  table->clearContents();
  table->setColumnCount(3);
  table->setHorizontalHeaderLabels(
      marks ? QStringList{QStringLiteral("姿态与设备"), QStringLiteral("标记编号"),
                          QStringLiteral("残差 / px")}
            : QStringList{QStringLiteral("姿态与设备"), QStringLiteral("RMS / px"),
                          QStringLiteral("标记点数")});
  QVector<int> indices;
  for (int i = 0; i < result.objects.size(); ++i) {
    const auto& object = result.objects[i];
    if (marks ? object.type == "Point" : object.values.contains("points")) indices.append(i);
  }
  table->setRowCount(indices.size());
  for (int row = 0; row < indices.size(); ++row) {
    const auto& object = result.objects[indices[row]];
    const QString name =
        marks ? QStringLiteral("姿态 %1 · 相机 %2")
                    .arg(int(object.values.value("viewIndex")) + 1, 2, 10, QChar('0'))
                    .arg(int(object.values.value("cameraIndex")) + 1)
              : object.label;
    cell(table, row, 0, name);
    table->item(row, 0)->setData(Qt::UserRole, indices[row]);
    for (int col : {1, 2})
      table->setItem(row, col, new QTableWidgetItem);
    table->item(row, 1)->setData(Qt::DisplayRole, object.measure);
    table->item(row, 2)->setData(Qt::DisplayRole,
                                 object.values.value(marks ? "residual" : "points"));
  }
  table->setSortingEnabled(true);
  table->clearSelection();
}

}  // namespace

MainWindow::MainWindow(bool persistSettings, QWidget* parent, const QString& workerProgram,
                       bool startInWorkflow)
    : QMainWindow(parent),
      session_(std::make_unique<StudioSession>()),
      ui_(std::make_unique<ShellUi>(this, workerProgram)) {
  session_->persistSettings = persistSettings;
  setObjectName("workbenchWindow");
  setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowSystemMenuHint |
                 Qt::WindowMinMaxButtonsHint);
  setWindowIcon(studioIcon("studio"));
  resize(1600, 900);
  setMinimumSize(1100, 760);
  setDockOptions(AllowNestedDocks | AllowTabbedDocks | AnimatedDocks);

  ui_->autoPreview = new QTimer(this);
  ui_->autoPreview->setSingleShot(true);
  ui_->autoPreview->setInterval(160);
  ui_->editHistory = new QUndoStack(this);
  ui_->editHistory->setObjectName("editHistory");
  ui_->editHistory->setUndoLimit(100);

  buildUi();
  buildMenus();
  setupSpatialUi();
  connectExecutionSignals();

  connect(ui_->editHistory, &QUndoStack::indexChanged, this, [this] {
    setDirty(!ui_->editHistory->isClean());
    updateActions();
  });
  syncParameters();
  ui_->defaultLayout = saveState(4);
  syncViewTools();
  if (session_->persistSettings) {
    QSettings s;
    restoreGeometry(s.value("window/geometry").toByteArray());
    const auto layout = s.value("window/layout-v6").toByteArray();
    if (!layout.isEmpty()) restoreState(layout, 4);
    for (int mode = 0; mode < 2; ++mode) {
      const auto key = QString("window/mode-%1/").arg(mode);
      ui_->modeLayouts[mode] = s.value(key + "docks-v6").toByteArray();
      ui_->modeViewSplits[mode] = s.value(key + "views").toByteArray();
      ui_->modeSpatialSplits[mode] = s.value(key + "spatial").toByteArray();
    }
    ui_->nodeOutputDock->setVisible(session_->workflowMode);
  }

  updateActions();
  refreshProperties();
  refreshFilm();
  setDirty(false);
  refreshContext();
  refreshWorkflow();
  setWorkflowMode(startInWorkflow);
  log(QStringLiteral("MV Studio 已就绪 · Qt %1 · 修改参数自动预览，F5 "
                     "运行当前，Ctrl+F5 单次运行，Shift+F5 连续运行。")
          .arg(qVersion()));
}

QStringList MainWindow::workflowNodeIds() const {
  return session_->workflowIds;
}

QString MainWindow::debugNodeId() const {
  return session_->debugNodeId;
}

int MainWindow::imageCount() const {
  return session_->images.size();
}

const Document& MainWindow::document() const {
  return session_->document;
}

const Result& MainWindow::result() const {
  return session_->result;
}

quint64 MainWindow::revision() const {
  return session_->revision;
}

QString MainWindow::lastError() const {
  return session_->lastError;
}

ImageView* MainWindow::imageView() const {
  return ui_->view;
}

ImageView* MainWindow::activeImageView() const {
  return session_->workflowMode ? ui_->nodeView : ui_->view;
}

NodeSettings MainWindow::rangeForNode(int index) const {
  return session_->rangeForNode(index);
}

const QVector<ModelResource>& MainWindow::modelResources() const {
  return session_->models;
}

void MainWindow::buildUi() {
  buildHeaderBar();
  buildCenterWorkspace();
  auto* resources = buildOperatorDock();
  buildNodePreviewDock();
  buildOutputDock(resources);
  buildStatusBar();
  connectWorkflowSignals();
}

void MainWindow::buildHeaderBar() {
  auto* shell = new QWidget(this);
  shell->setObjectName("appHeader");
  auto* shellLayout = new QVBoxLayout(shell);
  shellLayout->setContentsMargins(0, 0, 0, 0);
  shellLayout->setSpacing(0);
  constexpr int titleBarHeight = 60;
  auto* brand = new WindowChrome(shell);
  brand->setFixedHeight(titleBarHeight);
  auto* brandLayout = new QHBoxLayout(brand);
  brandLayout->setContentsMargins(12, 0, 8, 0);
  brandLayout->setSpacing(6);
  auto* identity = new QWidget(brand);
  identity->setObjectName("brandIdentity");
  identity->setFixedHeight(titleBarHeight);
  auto* identityLayout = new QHBoxLayout(identity);
  identityLayout->setContentsMargins(0, 0, 4, 0);
  identityLayout->setSpacing(6);
  auto* logo = new QLabel(QStringLiteral("MV"), identity);
  logo->setObjectName("brandLogo");
  logo->setAlignment(Qt::AlignCenter);
  logo->setFixedSize(30, 30);
  identityLayout->addWidget(logo);
  auto* title = new QLabel("MV Studio", identity);
  title->setObjectName("brandTitle");
  identityLayout->addWidget(title);
  brandLayout->addWidget(identity);
  auto* divider = new QFrame(brand);
  divider->setObjectName("brandDivider");
  divider->setFixedSize(1, 34);
  brandLayout->addWidget(divider);
  auto* metadata = new QWidget(brand);
  auto* metadataLayout = new QVBoxLayout(metadata);
  metadataLayout->setContentsMargins(0, 1, 0, 1);
  metadataLayout->setSpacing(0);
  auto* info = new QWidget(metadata);
  info->setObjectName("projectInfo");
  info->setFixedHeight(26);
  auto* infoLayout = new QHBoxLayout(info);
  // Match QMenuBar::item's left padding so the visible text aligns too.
  infoLayout->setContentsMargins(8, 0, 0, 0);
  infoLayout->setSpacing(6);
  ui_->projectCaption = new QLabel(QStringLiteral("未命名工程"), brand);
  ui_->projectCaption->setObjectName("projectCaption");
  ui_->projectCaption->setTextFormat(Qt::RichText);
  ui_->projectCaption->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  infoLayout->addWidget(ui_->projectCaption, 1);
  metadataLayout->addWidget(info);
  ui_->mainMenu = new QMenuBar(metadata);
  ui_->mainMenu->setObjectName("mainMenu");
  ui_->mainMenu->setNativeMenuBar(false);
  ui_->mainMenu->setFixedHeight(24);
  metadataLayout->addWidget(ui_->mainMenu);
  brandLayout->addWidget(metadata, 1);
  auto* modeSegment = new QWidget(brand);
  modeSegment->setObjectName("modeSwitcher");
  modeSegment->setFixedHeight(38);
  auto* modeLayout = new QHBoxLayout(modeSegment);
  modeLayout->setContentsMargins(3, 3, 3, 3);
  modeLayout->setSpacing(2);
  ui_->workbenchMode = new QToolButton(modeSegment);
  ui_->workbenchMode->setObjectName("workbenchMode");
  ui_->workbenchMode->setText(QStringLiteral("工作台"));
  ui_->workbenchMode->setToolTip(QStringLiteral("独立算子试验，配置与工作流节点分别保存"));
  ui_->workbenchMode->setIcon(studioIcon("window"));
  ui_->workbenchMode->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
  ui_->workbenchMode->setCheckable(true);
  ui_->workbenchMode->setChecked(true);
  modeLayout->addWidget(ui_->workbenchMode);
  ui_->workflowModeButton = new QToolButton(modeSegment);
  ui_->workflowModeButton->setObjectName("workflowMode");
  ui_->workflowModeButton->setText(QStringLiteral("工作流"));
  ui_->workflowModeButton->setToolTip(QStringLiteral("组织和调试具体节点实例、输入连线与整条流程"));
  ui_->workflowModeButton->setIcon(studioIcon("flow"));
  ui_->workflowModeButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
  ui_->workflowModeButton->setCheckable(true);
  modeLayout->insertWidget(0, ui_->workflowModeButton);
  for (auto* button : {ui_->workbenchMode, ui_->workflowModeButton}) {
    button->setFixedSize(88, 30);
    button->setIconSize(QSize(16, 16));
  }
  brandLayout->addWidget(modeSegment, 0, Qt::AlignVCenter);
  auto* theme = studioIconButton("sun", QStringLiteral("切换明暗主题"), brand);
  theme->setObjectName("themeButton");
  brandLayout->addWidget(theme);
  connect(theme, &QToolButton::clicked, this, [this] {
    session_->dark = !session_->dark;
    applyAppearance(*qApp, session_->dark);
  });
  connect(ui_->workbenchMode, &QToolButton::clicked, this, [this] {
    setWorkflowMode(false);
  });
  connect(ui_->workflowModeButton, &QToolButton::clicked, this, [this] {
    setWorkflowMode(true);
  });
  auto windowButton = [&](const char* name, const QString& label, const char* icon) {
    auto* button = studioIconButton(icon, label, brand);
    button->setObjectName(name);
    button->setFixedSize(36, 32);
    brandLayout->addWidget(button);
    return button;
  };
  auto* minimize = windowButton("minimizeWindow", QStringLiteral("最小化"), "minimize");
  ui_->maximizeButton = windowButton("maximizeWindow", QStringLiteral("最大化 / 还原"), "maximize");
  auto* close = windowButton("closeWindow", QStringLiteral("关闭程序"), "close");
  connect(minimize, &QToolButton::clicked, this, &QWidget::showMinimized);
  connect(ui_->maximizeButton, &QToolButton::clicked, this, [this] {
    if (isMaximized())
      showNormal();
    else
      showMaximized();
  });
  connect(close, &QToolButton::clicked, this, &QWidget::close);
  shellLayout->addWidget(brand);
  ui_->mainToolbar = new CommandToolbar(QStringLiteral("主工具栏"), shell);
  ui_->mainToolbar->setObjectName("mainToolbar");
  ui_->mainToolbar->setMovable(false);
  ui_->mainToolbar->setToolButtonStyle(Qt::ToolButtonIconOnly);
  ui_->mainToolbar->setIconSize(QSize(20, 20));
  ui_->mainToolbar->setFixedHeight(54);
  shellLayout->addWidget(ui_->mainToolbar);
  setMenuWidget(shell);
}

void MainWindow::buildCenterWorkspace() {
  auto* center = new QWidget(this);
  auto* layout = new QVBoxLayout(center);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(0);
  ui_->imagePane = new QWidget(center);
  ui_->imagePane->setObjectName("imagePane");
  auto* paneLayout = new QVBoxLayout(ui_->imagePane);
  paneLayout->setContentsMargins(0, 0, 0, 0);
  paneLayout->setSpacing(0);
  auto* paneHeader = new QWidget(ui_->imagePane);
  paneHeader->setObjectName("viewHeader");
  paneHeader->setFixedHeight(40);
  auto* paneRow = new QHBoxLayout(paneHeader);
  paneRow->setContentsMargins(0, 0, 8, 0);
  ui_->centerTab = new QTabBar(paneHeader);
  ui_->centerTab->setObjectName("centerTabs");
  ui_->centerTab->setExpanding(false);
  ui_->centerTab->addTab(studioIcon("view-2d"), QStringLiteral("2D视图"));
  paneRow->addWidget(ui_->centerTab);
  paneRow->addStretch();
  auto* backToFlow = new QToolButton(paneHeader);
  backToFlow->setObjectName("returnToWorkflow");
  backToFlow->setText(QStringLiteral("返回流程"));
  backToFlow->hide();
  paneRow->addWidget(backToFlow);
  connect(backToFlow, &QToolButton::clicked, this, [this] {
    const auto id = session_->debugNodeId;
    setWorkflowMode(true);
    const int node = session_->workflowIds.indexOf(id);
    if (node >= 0) ui_->workflowView->focusNode(node);
  });
  auto* header = new QWidget(paneHeader);
  ui_->canvasHeader = header;
  header->setObjectName("workflowHeader");
  auto* row = new QHBoxLayout(header);
  row->setContentsMargins(0, 0, 0, 0);
  ui_->imageTitle = new QLabel(header);
  ui_->imageTitle->hide();
  ui_->workflowOutputChoice = new OutputNodeChoice(header);
  ui_->workflowOutputChoice->setObjectName("workflowOutputChoice");
  ui_->workflowOutputChoice->setToolTip(
      QStringLiteral("选择整条流程运行及导出的结果节点；查看节点不会改变此设置"));
  row->addWidget(ui_->workflowOutputChoice);
  connect(ui_->workflowOutputChoice, QOverload<int>::of(&QComboBox::activated), this,
          [this](int row) {
            EditGuard edit(*this, QStringLiteral("指定流程输出"));
            session_->workflowOutput = ui_->workflowOutputChoice->itemData(row).toInt();
            workflowChanged();
          });
  auto* graphFit = new QPushButton(studioIcon("fit"), QString(), header);
  graphFit->setObjectName("workflowFitButton");
  graphFit->setToolTip(QStringLiteral("适应流程"));
  graphFit->setAccessibleName(QStringLiteral("适应流程"));
  graphFit->setFixedSize(36, 32);
  graphFit->setIconSize(QSize(20, 20));
  ui_->nodeSearch = new SourceChoice(header, true);
  ui_->nodeSearch->setObjectName("workflowNodeSearch");
  ui_->nodeSearch->lineEdit()->setPlaceholderText(QStringLiteral("查找节点…"));
  ui_->nodeSearch->setMaximumWidth(190);
  row->addWidget(ui_->nodeSearch);
  row->addWidget(graphFit);
  connect(ui_->nodeSearch, QOverload<int>::of(&QComboBox::activated), this, [this](int index) {
    const auto id = ui_->nodeSearch->itemData(index).toString();
    const int node = session_->workflowIds.indexOf(id);
    if (node >= 0) ui_->workflowView->focusNode(node);
    ui_->nodeSearch->setCurrentIndex(-1);
  });
  auto* arrangement = studioIconButton("layout", QStringLiteral("流程布局"), header);
  arrangement->setObjectName("workflowNavigation");
  arrangement->setPopupMode(QToolButton::InstantPopup);
  auto* navigation = new QMenu(arrangement);
  navigation->setObjectName("workflowNavigationMenu");
  auto* focus = navigation->addAction(QStringLiteral("适应所选节点"));
  focus->setObjectName("fitSelectedNodes");
  connect(focus, &QAction::triggered, this, [this] {
    ui_->workflowView->fitSelection();
  });
  navigation->addSeparator();
  for (const auto& pair : QVector<QPair<QString, WorkflowView::Arrangement>>{
           {QStringLiteral("左对齐"), WorkflowView::Arrangement::Left},
           {QStringLiteral("顶对齐"), WorkflowView::Arrangement::Top},
           {QStringLiteral("水平等距"), WorkflowView::Arrangement::Horizontal},
           {QStringLiteral("垂直等距"), WorkflowView::Arrangement::Vertical}}) {
    auto* action = navigation->addAction(pair.first);
    action->setData(int(pair.second));
    connect(action, &QAction::triggered, this, [this, pair] {
      ui_->workflowView->arrangeSelection(pair.second);
    });
  }
  connect(navigation, &QMenu::aboutToShow, this, [this, navigation] {
    const int count = ui_->workflowView->selectedNodes().size();
    for (auto* action : navigation->actions())
      if (action->data().isValid())
        action->setEnabled(count >= (action->data().toInt() >= 2 ? 3 : 2));
  });
  navigation->addSeparator();
  auto* overview = navigation->addAction(QStringLiteral("超界总览"));
  overview->setToolTip(QStringLiteral("画布超出窗口时显示流程总览"));
  overview->setCheckable(true);
  overview->setChecked(true);
  connect(overview, &QAction::toggled, this, [this](bool value) {
    ui_->workflowView->setOverviewEnabled(value);
  });
  arrangement->setMenu(navigation);
  row->addWidget(arrangement);
  paneRow->addWidget(header);
  header->hide();
  paneLayout->addWidget(paneHeader);
  ui_->centerPages = new QStackedWidget(center);
  ui_->view = new ImageView(ui_->centerPages);
  ui_->centerPages->addWidget(ui_->view);
  ui_->workflowView = new WorkflowView(ui_->centerPages);
  ui_->centerPages->addWidget(ui_->workflowView);
  ui_->views = new ViewSplitter(Qt::Horizontal, center);
  ui_->views->setObjectName("imageViews");
  paneLayout->addWidget(ui_->centerPages, 1);
  ui_->views->addWidget(ui_->imagePane);
  ui_->modelView = new ModelView(ui_->views);
  ui_->modelView->setObjectName("workbenchModelView");
  ui_->views->addWidget(ui_->modelView);
  connect(ui_->modelView, &ModelView::loadRequested, this, &MainWindow::loadModel);
  ui_->modelView->hide();
  ui_->views->setChildrenCollapsible(false);
  layout->addWidget(ui_->views, 1);
  connect(graphFit, &QPushButton::clicked, this, [this] {
    ui_->workflowView->fitGraph();
  });
  ui_->filmstrip = new FilmstripWidget(center);
  connect(ui_->filmstrip, &FilmstripWidget::trackActivated, this, [this](int row) {
    const int node = ui_->filmstrip->trackChoice()->itemData(row).toInt();
    if (node < 0 || node >= session_->workflow.size()) return;
    if (!session_->workflowMode) {
      if (!session_->nodeContext()) session_->workbenchParameters = session_->document.parameters;
      session_->debugNodeId = session_->workflowIds[node];
    }
    session_->activeInputKey = session_->workflow[node].options.value("binding").toString();
    session_->selectedStep = node;
    session_->document.parameters = session_->workflow[node];
    syncParameters();
    refreshWorkflow();
  });
  connect(ui_->filmstrip, &FilmstripWidget::selectAllRequested, this, &MainWindow::selectImages);
  connect(ui_->filmstrip, &FilmstripWidget::removeRequested, this, &MainWindow::removeImages);
  connect(ui_->filmstrip, &FilmstripWidget::resourceManagerRequested, this,
          &MainWindow::showCaptureManager);
  connect(ui_->filmstrip, &FilmstripWidget::visibleWindowInvalidated, this,
          &MainWindow::refreshFilm);
  layout->addWidget(ui_->filmstrip);
  setCentralWidget(center);
  buildImageLayers(ui_->view);
  connect(ui_->view, &ImageView::roiChanged, this, &MainWindow::applyDocumentRoi);
}

QDockWidget* MainWindow::buildOperatorDock() {
  auto* resources = new QDockWidget(QStringLiteral("算子"), this);
  resources->setObjectName("resourcesDock");
  resources->setMinimumWidth(180);
  auto* libraryPage = new QWidget(resources);
  auto* libLayout = new QVBoxLayout(libraryPage);
  libLayout->setContentsMargins(6, 6, 6, 6);
  auto* operatorsTitle = new QLabel(QStringLiteral("算子"), libraryPage);
  operatorsTitle->setObjectName("operatorsHeading");
  libLayout->addWidget(operatorsTitle);
  auto* search = new QLineEdit(libraryPage);
  search->setObjectName("operatorSearch");
  search->setPlaceholderText(QStringLiteral("搜索算子或功能…"));
  libLayout->addWidget(search);
  ui_->library = new OperatorLibrary(ui_->workflowView, libraryPage, [this](QPointF position) {
    addWorkflowNode(Algorithm::ImageInput, position, -1, -3, true);
  });
  ui_->library->setDragEnabled(session_->workflowMode);
  ui_->library->setDefaultDropAction(Qt::CopyAction);
  ui_->library->setObjectName("operatorLibrary");
  ui_->library->setHeaderHidden(true);
  ui_->library->setIndentation(0);
  ui_->library->setRootIsDecorated(false);
  ui_->library->setExpandsOnDoubleClick(false);
  ui_->library->setIconSize(QSize(16, 16));
  ui_->recentGroup = new QTreeWidgetItem(ui_->library, {QStringLiteral("最近使用")});
  ui_->recentGroup->setHidden(true);
  libLayout->addWidget(ui_->library);
  QMap<QString, QTreeWidgetItem*> categories;
  using A = Algorithm;
  for (const auto id : {A::ImageInput,
                        A::SequenceInput,
                        A::Gray,
                        A::Filter,
                        A::ImageEnhance,
                        A::ImageMorph,
                        A::ImageGradient,
                        A::ImageAffine,
                        A::Polar,
                        A::ShapeMatch,
                        A::NccMatch,
                        A::Regions,
                        A::RegionMorph,
                        A::RegionBoolean,
                        A::RegionFilter,
                        A::RegionFeatures,
                        A::Edges,
                        A::ContourProcess,
                        A::ContourFilter,
                        A::LineFit,
                        A::CircleFit,
                        A::EllipseFit,
                        A::RectangleFit,
                        A::Measure,
                        A::GrayStats,
                        A::ScaleCalibration,
                        A::PlaneMeasure,
                        A::Judge,
                        A::CalibrationDetect,
                        A::MonoCalibration,
                        A::StereoCalibration,
                        A::StructuredCalibration,
                        A::ImageRectify,
                        A::StereoRectify,
                        A::StereoDisparity,
                        A::DisparityFilter,
                        A::StereoReconstruct,
                        A::StructuredDecode,
                        A::StructuredReconstruct,
                        A::CloudSelect,
                        A::PlaneFit,
                        A::SphereFit,
                        A::CloudMeasure}) {
    const auto& op = operatorDefinition(id);
    if (!categories.contains(op.category))
      categories[op.category] = new QTreeWidgetItem(ui_->library, {op.category});
    auto* item = new QTreeWidgetItem(categories[op.category], {op.name});
    item->setData(0, Qt::UserRole, static_cast<int>(op.id));
    item->setToolTip(0, op.description);
    item->setIcon(0, studioIcon(operatorIconName(op.id)));
    if (op.id == Algorithm::ImageInput) {
      auto* multi = new QTreeWidgetItem(categories[op.category], {QStringLiteral("多视输入")});
      multi->setData(0, Qt::UserRole, int(Algorithm::ImageInput));
      multi->setData(0, inputModeRole, true);
      multi->setToolTip(
          0,
          QStringLiteral(
              "一组左右相机图像作为一个数据；拖入后可直接添加双目数据，标定在双目校正节点配置。"));
      multi->setIcon(0, studioIcon(operatorIconName(Algorithm::StereoImage)));
    }
  }
  ui_->library->expandAll();
  auto sectionIcon = [this](QTreeWidgetItem* item) {
    item->setIcon(0, studioIcon(item->isExpanded() ? "chevronDown" : "chevronRight"));
  };
  for (int i = 0; i < ui_->library->topLevelItemCount(); ++i) {
    auto* group = ui_->library->topLevelItem(i);
    group->setFlags(group->flags() & ~Qt::ItemIsSelectable);
    sectionIcon(group);
  }
  static_cast<OperatorLibrary*>(ui_->library)->refreshSections();
  connect(ui_->library, &QTreeWidget::itemExpanded, this, sectionIcon);
  connect(ui_->library, &QTreeWidget::itemCollapsed, this, sectionIcon);
  buildNodeLibrary(libraryPage, resources);
  addDockWidget(Qt::LeftDockWidgetArea, resources);
  connect(search, &QLineEdit::textChanged, this, &MainWindow::refreshOperatorSearch);
  connect(ui_->library, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item, int) {
    if (!item->data(0, Qt::UserRole).isValid()) {
      item->setExpanded(!item->isExpanded());
      return;
    }
    if (item->data(0, Qt::UserRole).isValid()) {
      if (!session_->workflowMode) {
        selectBasicOperator(static_cast<Algorithm>(item->data(0, Qt::UserRole).toInt()));
        return;
      }
      if (session_->workflowMode) session_->selectedStep = -3;
      ui_->parameterPanel->algorithmSelector()->setCurrentIndex(
          ui_->parameterPanel->algorithmSelector()->findData(item->data(0, Qt::UserRole)));
      if (item->data(0, Qt::UserRole).toInt() == int(Algorithm::ImageInput)) {
        session_->document.parameters.options["inputMode"] =
            item->data(0, inputModeRole).toBool() ? 1 : 0;
        syncParameters();
      }
      if (session_->workflowMode) refreshWorkflow();
    }
  });
  return resources;
}

void MainWindow::buildNodePreviewDock() {
  ui_->nodeOutputDock = new NodeViewDock(QStringLiteral("视图"), this);
  ui_->nodeOutputDock->setObjectName("nodeOutputDock");
  auto* nodeTabs = new QTabWidget(ui_->nodeOutputDock);
  ui_->nodeViewTabs = nodeTabs;
  nodeTabs->tabBar()->setElideMode(Qt::ElideRight);
  nodeTabs->tabBar()->setMinimumWidth(0);
  nodeTabs->setObjectName("nodeOutputTabs");
  ui_->nodeOutputPanel = new QWidget(nodeTabs);
  ui_->nodeOutputPanel->setAutoFillBackground(true);
  auto* previewLayout = new QVBoxLayout(ui_->nodeOutputPanel);
  previewLayout->setContentsMargins(0, 0, 0, 0);
  previewLayout->setSpacing(0);
  ui_->nodeView = new ImageView(ui_->nodeOutputPanel);
  ui_->nodeView->setObjectName("nodeOutputView");
  ui_->nodeView->setRoiEditingEnabled(true);
  ui_->nodeView->setMinimumSize(180, 120);
  ui_->nodeView->setEmptyText(QStringLiteral("运行流程后查看节点输出"));
  previewLayout->addWidget(ui_->nodeView, 1);
  buildImageLayers(ui_->nodeView);
  buildImageNavigation(ui_->nodeView);
  connect(ui_->nodeView, &ImageView::roiChanged, this, &MainWindow::applyDocumentRoi);
  nodeTabs->addTab(ui_->nodeOutputPanel, QStringLiteral("视图"));
  auto* typeCorner = new QWidget(nodeTabs);
  typeCorner->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
  auto* typeLayout = new QHBoxLayout(typeCorner);
  typeLayout->setContentsMargins(0, 0, 8, 0);
  ui_->nodeOutputType = new QLabel(typeCorner);
  ui_->nodeOutputType->setObjectName("outputType");
  ui_->nodeOutputType->setMinimumWidth(54);
  ui_->nodeOutputType->setAlignment(Qt::AlignCenter);
  typeLayout->setSpacing(2);
  typeLayout->addWidget(ui_->nodeOutputType);
  ui_->pinView = studioIconButton("pin", QStringLiteral("固定观察此节点"), typeCorner);
  ui_->pinView->setObjectName("pinNodeView");
  ui_->pinView->setCheckable(true);
  ui_->compareSource = studioIconButton("compare", QStringLiteral("选择对比来源"), typeCorner);
  ui_->compareSource->setObjectName("compareSourceButton");
  ui_->compareSource->setPopupMode(QToolButton::InstantPopup);
  ui_->compareSource->hide();
  auto* comparisons = new QMenu(ui_->compareSource);
  auto* comparisonGroup = new QActionGroup(comparisons);
  for (bool input : {true, false}) {
    auto* action = comparisons->addAction(input ? QStringLiteral("节点输入 ↔ 输出")
                                                : QStringLiteral("原始图像 ↔ 输出"));
    action->setObjectName(input ? "compareNodeInputAction" : "compareOriginalAction");
    action->setCheckable(true);
    action->setChecked(input);
    comparisonGroup->addAction(action);
    connect(action, &QAction::triggered, this, [this, input] {
      ui_->compareNodeInput = input;
      refreshNodeOutput();
    });
  }
  ui_->compareSource->setMenu(comparisons);
  ui_->floatView = studioIconButton("maximize", QStringLiteral("弹出并放大视图"), typeCorner);
  ui_->floatView->setObjectName("floatNodeView");
  for (auto* button : {ui_->pinView, ui_->compareSource, ui_->floatView}) {
    button->setFixedSize(26, 28);
    button->setIconSize(QSize(16, 16));
    button->setStyleSheet("QToolButton{padding:3px;min-height:0;min-width:0;}");
    typeLayout->addWidget(button);
  }
  connect(ui_->pinView, &QToolButton::clicked, this, [this](bool checked) {
    ui_->pinnedViewNode = checked ? session_->workflowIds.value(viewNodeIndex()) : QString();
    refreshNodeOutput();
  });
  connect(ui_->floatView, &QToolButton::clicked, this, [this] {
    setNodeViewFloating(!ui_->nodeOutputDock->isFloating());
  });
  connect(ui_->nodeOutputDock, &QDockWidget::topLevelChanged, this, [this] {
    refreshViewIdentity();
  });
  nodeTabs->setCornerWidget(typeCorner, Qt::TopRightCorner);
  ui_->nodeOutputDock->setWidget(nodeTabs);
  addDockWidget(Qt::RightDockWidgetArea, ui_->nodeOutputDock);
}

void MainWindow::buildOutputDock(QDockWidget* resources) {
  auto* output = new NodeViewDock(QStringLiteral("参数与结果"), this);
  ui_->outputDock = output;
  output->setObjectName("outputDock");
  auto* tabs = new QTabWidget(output);
  ui_->outputTabs = tabs;
  tabs->setObjectName("outputTabs");
  ui_->operatorScroll = new QScrollArea(tabs);
  ui_->operatorScroll->setObjectName("parameterScroll");
  ui_->operatorScroll->setWidgetResizable(true);
  ui_->operatorScroll->setFrameShape(QFrame::NoFrame);
  ui_->operatorScroll->setMinimumHeight(100);
  ui_->parameterPanel = new BasicParameterPanel(
      [this](QVBoxLayout* rangeLayout, QWidget* rangeDetails) {
        buildRangeUi(rangeLayout, rangeDetails);
      },
      [this](BasicParameterPanel& panel) {
        ui_->parameterPanel = &panel;
        buildGeometryUi(panel);
      },
      ui_->operatorScroll);
  connect(ui_->parameterPanel, &BasicParameterPanel::parameterEdited, this,
          &MainWindow::parametersChangedFrom);
  connect(ui_->parameterPanel, &BasicParameterPanel::resetRequested, this,
          &MainWindow::resetOperatorParameters);
  connect(ui_->parameterPanel, &BasicParameterPanel::referencePathEdited, this,
          [this](const QString& path) {
            if (!session_->syncing && !path.isEmpty()) setReferenceImage(path);
          });
  ui_->operatorScroll->setWidget(ui_->parameterPanel);
  tabs->addTab(ui_->operatorScroll, QStringLiteral("参数"));
  auto* grip = new QWidget(resources);
  grip->setObjectName("dockGrip");
  grip->setFixedHeight(7);
  grip->setToolTip(QStringLiteral("拖动调整面板，双击浮动"));
  resources->setTitleBarWidget(grip);
  auto* page = new QWidget(tabs);
  auto* outLayout = new QVBoxLayout(page);
  outLayout->setContentsMargins(8, 4, 8, 5);
  ui_->summary = wrappingLabel(page);
  ui_->summary->setObjectName("secondaryText");
  ui_->summary->setText(QStringLiteral("尚未运行"));
  auto* resultHeader = new QHBoxLayout;
  ui_->resultState = new QLabel(QStringLiteral("尚未运行"), page);
  ui_->resultState->setObjectName("resultState");
  ui_->resultState->setProperty("state", "empty");
  resultHeader->addWidget(ui_->resultState);
  resultHeader->addWidget(ui_->summary, 1);
  outLayout->addLayout(resultHeader);
  ui_->calibrationDetails = new QComboBox(page);
  ui_->calibrationDetails->setObjectName("calibrationResultDetails");
  ui_->calibrationDetails->setAccessibleName(QStringLiteral("标定结果明细"));
  ui_->calibrationDetails->addItems(
      {QStringLiteral("各姿态重投影误差"), QStringLiteral("当前姿态标记点")});
  ui_->calibrationDetails->hide();
  outLayout->addWidget(ui_->calibrationDetails);
  connect(ui_->calibrationDetails, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
          [this](int page) {
            showCalibrationDetails(ui_->results, ui_->inspectedResult, page == 1);
            ui_->objectInfo->setText(QStringLiteral("选择一行查看明细"));
          });
  ui_->results =
      table(page, {QStringLiteral("对象"), QStringLiteral("类型"), QStringLiteral("测量值")});
  ui_->results->setObjectName("resultsTable");
  outLayout->addWidget(ui_->results, 1);
  ui_->objectInfo = wrappingLabel(page);
  ui_->objectInfo->setObjectName("secondaryText");
  ui_->objectInfo->setText(QStringLiteral("选中对象后查看坐标详情"));
  outLayout->addWidget(ui_->objectInfo);
  tabs->addTab(page, QStringLiteral("结果"));
  ui_->variables =
      table(tabs, {QStringLiteral("变量"), QStringLiteral("类型"), QStringLiteral("数量")});
  ui_->variables->setObjectName("variablesTable");
  tabs->addTab(ui_->variables, QStringLiteral("变量"));
  ui_->logs = new QPlainTextEdit(tabs);
  ui_->logs->setObjectName("executionLog");
  ui_->logs->setReadOnly(true);
  ui_->logs->setMaximumBlockCount(2000);
  tabs->addTab(ui_->logs, QStringLiteral("日志"));
  output->setWidget(tabs);
  addDockWidget(Qt::RightDockWidgetArea, output);
  splitDockWidget(ui_->nodeOutputDock, output, Qt::Vertical);
  resizeDocks({resources, ui_->nodeOutputDock, output}, {218, 340, 340}, Qt::Horizontal);
  ui_->nodeOutputDock->hide();
  resizeDocks({output}, {725}, Qt::Vertical);
  connect(ui_->results, &QTableWidget::itemSelectionChanged, this, [this] {
    int i = selectedResultObject();
    if (!viewPinnedElsewhere())
      (session_->workflowMode ? ui_->nodeView : ui_->view)->selectResult(i);
    if (i >= 0 && i < ui_->inspectedResult.objects.size()) {
      const auto& o = ui_->inspectedResult.objects[i];
      ui_->objectInfo->setText((o.type == "Value" || o.type == "Plane3D") && o.overlay.isEmpty()
                                   ? o.label + " · " + QString::number(o.measure, 'g', 10) + " " +
                                         o.unit
                                   : QStringLiteral("对象 %1 · Row %2 · Column %3\n角度 %4°")
                                         .arg(i + 1)
                                         .arg(o.center.y(), 0, 'f', 3)
                                         .arg(o.center.x(), 0, 'f', 3)
                                         .arg(o.angle, 0, 'f', 3));
      if (!o.values.isEmpty()) {
        QStringList values;
        for (auto it = o.values.begin(); it != o.values.end(); ++it)
          values << it.key() + " = " + QString::number(it.value(), 'g', 8);
        ui_->objectInfo->setText(ui_->objectInfo->text() + "\n" + values.join(" · "));
      }
    }
  });
  ui_->results->setSortingEnabled(true);
  ui_->results->sortItems(0, Qt::AscendingOrder);
  ui_->results->setToolTip(QStringLiteral("点击列标题排序；双击对象定位到图像，编号不随排序变化"));
  connect(ui_->results, &QTableWidget::cellDoubleClicked, this, [this](int, int) {
    if (!viewPinnedElsewhere()) activeImageView()->focusResult(selectedResultObject());
  });
  for (auto* image : {ui_->view, ui_->nodeView}) {
    connect(image, &ImageView::resultPicked, this, [this](int index) {
      selectResultObject(index);
    });
    connect(image, &ImageView::resultActivated, this, [this](int index) {
      selectResultObject(index, true);
    });
  }
}

void MainWindow::buildStatusBar() {
  ui_->imageInfo = new QLabel(this);
  ui_->imageInfo->setObjectName("imageMetadata");
  ui_->imageInfo->setToolTip(QStringLiteral("当前输入图像的尺寸、通道数、原始像素类型及显示映射"));
  ui_->view->setPixelText(QStringLiteral("Row — · Col — · 原始图像"));
  ui_->operatorStatus = new QLabel(QStringLiteral("算子状态 · 就绪"), this);
  ui_->operatorStatus->setObjectName("operatorStatus");
  ui_->operatorStatus->setTextFormat(Qt::PlainText);
  ui_->operatorStatus->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  ui_->workbenchTiming = new QLabel(this);
  ui_->workbenchTiming->setObjectName("workbenchTiming");
  ui_->workbenchTiming->setToolTip(QStringLiteral("当前算子的执行耗时"));
  ui_->workbenchTiming->hide();
  ui_->zoomStatus = new QLabel(this);
  ui_->zoomStatus->setObjectName("imageZoomStatus");
  ui_->taskStatus = new QLabel(QStringLiteral("就绪"), this);
  ui_->taskStatus->setObjectName("taskStatus");
  ui_->taskStatus->setMinimumWidth(150);
  ui_->progress = new QProgressBar(this);
  ui_->progress->setRange(0, 0);
  ui_->progress->setMaximumWidth(90);
  ui_->progress->hide();
  statusBar()->addWidget(ui_->imageInfo);
  statusBar()->addWidget(ui_->operatorStatus, 1);
  ui_->locateIssue = new QToolButton(this);
  ui_->locateIssue->setObjectName("locateOperatorIssue");
  ui_->locateIssue->setText(QStringLiteral("定位问题"));
  ui_->locateIssue->hide();
  statusBar()->addWidget(ui_->locateIssue);
  connect(ui_->locateIssue, &QToolButton::clicked, this, &MainWindow::locateIssue);
  statusBar()->addPermanentWidget(ui_->zoomStatus);
  statusBar()->addPermanentWidget(ui_->progress);
  statusBar()->addPermanentWidget(ui_->taskStatus);
  statusBar()->addPermanentWidget(ui_->workbenchTiming);
  connect(ui_->view, &ImageView::cursorPixel, this, [this](int row, int col) {
    samplePixel(ui_->view, row, col);
  });
  for (auto* target : {ui_->view, ui_->nodeView})
    connect(target, &ImageView::zoomChanged, this, [this, target](double scale) {
      if (target != activeImageView()) return;
      ui_->zoomStatus->setText(QStringLiteral("图像 %1%").arg(scale * 100, 0, 'f', 0));
      ui_->zoomStatus->setVisible(ui_->view2d && ui_->view2d->isChecked() && target->hasImage());
    });
}

void MainWindow::connectWorkflowSignals() {
  connect(ui_->workflowView, &WorkflowView::stepSelected, this, [this](int i) {
    if (i < -2 || i >= session_->workflow.size()) return;
    ++ui_->editNavigation;
    session_->selectedStep = i;
    if (i >= 0) {
      session_->document.parameters = session_->workflow[i];
      syncParameters();
    }
    ui_->roiPurpose->setCurrentIndex(0);
    refreshWorkflow();
    if (session_->workflowMode && viewNodeIndex() == i && ui_->spatialView &&
        !ui_->spatialView->points.isEmpty() && !ui_->view3d->isChecked()) {
      ui_->view3d->setChecked(true);
      updateViews();
    }
  });
  connect(ui_->workflowView, &WorkflowView::nodeAdded, this, [this](int tool, QPointF position) {
    addWorkflowNode(static_cast<Algorithm>(tool), position);
  });
  connect(ui_->workflowView, &WorkflowView::nodeInserted, this,
          [this](int tool, QPointF position, int target, int source) {
            addWorkflowNode(static_cast<Algorithm>(tool), position, target, source);
          });
  connect(ui_->workflowView, &WorkflowView::nodeRemoved, this, &MainWindow::removeWorkflowNode);
  connect(ui_->workflowView, &WorkflowView::nodeDebugRequested, this, [this](int index) {
    if (index >= 0 && index < session_->workflowIds.size()) debugNode(session_->workflowIds[index]);
  });
  connect(ui_->workflowView, &WorkflowView::nodeRenamed, this, &MainWindow::requestNodeRename);
  connect(ui_->workflowView, &WorkflowView::inputChanged, this, &MainWindow::connectWorkflowNode);
  connect(ui_->workflowView, &WorkflowView::namedInputRequested, this,
          &MainWindow::chooseNamedInput);
  connect(ui_->workflowView, &WorkflowView::namedInputSelected, this, &MainWindow::bindNamedInput);
  connect(ui_->workflowView, &WorkflowView::connectionRewired, this,
          &MainWindow::rewireWorkflowConnection);
  connect(ui_->workflowView, &WorkflowView::inputSelected, this, &MainWindow::selectWorkflowInput);
  connect(ui_->workflowView, &WorkflowView::typedInputSelected, this,
          [this](int target, const QString& type, int source) {
            if (ui_->runQueue.active() || target < 0 || target >= session_->workflow.size()) return;
            if (type == "ObjectA" || type == "ObjectB") {
              if (source == NodeIndex::PrimarySource &&
                  captureTool(session_->workflow[target].algorithm)) {
                connectWorkflowNode(target, source);
                return;
              }
              bindGeometryInput(target, source, type == "ObjectB");
              return;
            }
            if (!workflowObjectSources(session_->workflowGraph(), target, type).contains(source))
              return;
            EditGuard edit(*this, QStringLiteral("选择数据来源"));
            session_->selectedStep = target;
            session_->document.parameters = session_->workflow[target];
            auto& s = session_->editableRange();
            if (type == "Region") {
              s.scope = ScopeMode::Region;
              s.regionSource = source;
            } else {
              s.poseSource = source;
              s.poseReferenceSet = false;
            }
            rangeChanged();
            refreshWorkflow();
          });
  connect(ui_->workflowView, &WorkflowView::typedConnectionRemoved, this,
          [this](int target, const QString& role, int source) {
            if (ui_->runQueue.active() || target < 0 || target >= session_->workflow.size()) return;
            EditGuard edit(*this, QStringLiteral("断开类型化输入"));
            auto clear = [&](NodeSettings& setting) {
              auto& index = role == "ObjectA" ? setting.dataA : setting.dataB;
              if (index == source) index = NodeIndex::Unconnected;
              if (setting.inputs.contains(role)) setting.inputs[role].node = NodeIndex::Unconnected;
            };
            clear(session_->sharedRanges[target]);
            for (auto& image : session_->images)
              if (target < image.document.nodeSettings.size())
                clear(image.document.nodeSettings[target]);
            if (target < session_->document.nodeSettings.size())
              clear(session_->document.nodeSettings[target]);
            const auto settings = session_->document.rangeOverrides.value(target)
                                      ? session_->document.nodeSettings.value(target)
                                      : session_->sharedRanges.value(target);
            if (settings.dataA != source && settings.dataB != source)
              session_->workflowLinks[target].removeAll(source);
            session_->selectedStep = target;
            workflowChanged();
          });
  connect(ui_->workflowView, &WorkflowView::connectionRemoved, this,
          &MainWindow::disconnectWorkflowNode);
  connect(ui_->workflowView, &WorkflowView::dependencyAdded, this, [this](int target, int source) {
    if (ui_->runQueue.active() || target < 0 || target >= session_->workflow.size() ||
        source < -1 || source >= session_->workflow.size())
      return;
    auto links = session_->workflowLinks;
    if (links[target].contains(source)) return;
    links[target].append(source);
    try {
      workflowOrder(WorkflowGraphView(session_->workflow, session_->workflowInputs, links), true);
    } catch (const std::exception& error) {
      setOperatorStatus(QStringLiteral("依赖无效"), "error", QString::fromUtf8(error.what()));
      return;
    }
    EditGuard edit(*this, QStringLiteral("添加依赖连线"));
    session_->workflowLinks = std::move(links);
    workflowChanged();
  });
  connect(ui_->nodeView, &ImageView::cursorPixel, this, [this](int row, int col) {
    samplePixel(ui_->nodeView, row, col);
  });
  connect(ui_->workflowView, &WorkflowView::editRejected, this, [this](const QString& reason) {
    setOperatorStatus(QStringLiteral("连线无效"), "error", reason);
  });
  connect(ui_->workflowView, &WorkflowView::nodeMoveStarted, this, [this] {
    ui_->nodeMoveEdit = std::make_unique<EditGuard>(*this, QStringLiteral("移动节点"));
  });
  connect(ui_->workflowView, &WorkflowView::nodeMoveFinished, this, [this] {
    ui_->nodeMoveEdit.reset();
  });
  connect(ui_->workflowView, &WorkflowView::nodeMoved, this, [this](int index, QPointF position) {
    if (session_->workflowPositions.size() != session_->workflow.size() + 1) {
      session_->workflowPositions.clear();
      for (int i = 0; i <= session_->workflow.size(); ++i)
        session_->workflowPositions.append(QPointF(45 + i % 3 * 240, 65 + i / 3 * 140));
    }
    session_->workflowPositions[index + 1] = position;
    setDirty(true);
  });
}

void MainWindow::buildImageLayers(ImageView* target) {
  auto* layerRail = new QFrame(target);
  layerRail->setObjectName("layerTools");
  auto* rail = new QVBoxLayout(layerRail);
  rail->setContentsMargins(4, 4, 4, 4);
  rail->setSpacing(3);
  const QStringList names{QStringLiteral("原始图像"), QStringLiteral("结果图像"),
                          QStringLiteral("ROI"), QStringLiteral("结果元素")};
  const QStringList icons{"image", "result", "rect", "layers"};
  for (int i = 0; i < names.size(); ++i) {
    auto* b = studioIconButton(icons[i], names[i], layerRail);
    b->setObjectName("layerButton" + QString::number(i));
    b->setCheckable(true);
    rail->addWidget(b);
    connect(b, &QToolButton::toggled, this, [target, i](bool checked) {
      target->setLayerVisible(static_cast<ImageView::Layer>(i), checked);
    });
  }
  auto* compare = studioIconButton(
      "compare", QStringLiteral("卷帘对比：拖动图中分隔线，左侧原图 / 右侧结果"), layerRail);
  compare->setObjectName("compareButton");
  compare->setCheckable(true);
  rail->addWidget(compare);
  auto* quality = studioIconButton("points",
                                   QStringLiteral("拟合质量：选中拟合对象后显示采样点，绿色为容差"
                                                  "内，橙色为容差外；不代表 SDK 的内点/剔除点"),
                                   layerRail);
  quality->setObjectName("fitQualityToggle");
  quality->setCheckable(true);
  rail->insertWidget(rail->indexOf(compare), quality);
  connect(quality, &QToolButton::toggled, target, &ImageView::setQualityVisible);
  connect(compare, &QToolButton::toggled, target, &ImageView::setCompare);
  connect(compare, &QToolButton::clicked, this, [this, target] {
    if (session_->workflowMode && target == ui_->nodeView) refreshNodeOutput();
  });
  connect(target, &ImageView::displayStateChanged, this, &MainWindow::syncViewTools);
  connect(target, &ImageView::toolChanged, this, &MainWindow::syncViewTools);
}

void MainWindow::buildImageNavigation(ImageView* target) {
  auto* rail = new QFrame(target);
  rail->setObjectName("viewTools");
  auto* layout = new QVBoxLayout(rail);
  layout->setContentsMargins(4, 4, 4, 4);
  layout->setSpacing(3);
  for (const auto& pair :
       QVector<QPair<QString, ImageView::Tool>>{{"select", ImageView::Tool::Select},
                                                {"pan", ImageView::Tool::Pan},
                                                {"rect", ImageView::Tool::Rectangle},
                                                {"circle", ImageView::Tool::Circle}}) {
    auto* button = studioIconButton(
        pair.first,
        pair.second == ImageView::Tool::Pan         ? QStringLiteral("平移")
        : pair.second == ImageView::Tool::Rectangle ? QStringLiteral("矩形 ROI")
        : pair.second == ImageView::Tool::Circle    ? QStringLiteral("圆形 ROI")
                                                    : QStringLiteral("选择 / 调整 ROI"),
        rail);
    QAction* shared = nullptr;
    if (target == ui_->view) {
      shared = pair.second == ImageView::Tool::Select      ? ui_->selectAction
               : pair.second == ImageView::Tool::Pan       ? ui_->panAction
               : pair.second == ImageView::Tool::Rectangle ? ui_->rectangleAction
                                                           : ui_->circleAction;
      button->setDefaultAction(shared);
    }
    button->setObjectName("imageTool" + QString::number(int(pair.second)));
    button->setProperty("imageTool", int(pair.second));
    button->setCheckable(true);
    if (pair.second == ImageView::Tool::Rectangle || pair.second == ImageView::Tool::Circle) {
      auto* menu = new QMenu(button);
      auto* action =
          menu->addAction(pair.second == ImageView::Tool::Rectangle ? QStringLiteral("旋转矩形 ROI")
                                                                    : QStringLiteral("环形 ROI"));
      action->setObjectName(pair.second == ImageView::Tool::Rectangle ? "rotatedRoiAction"
                                                                      : "annulusRoiAction");
      connect(action, &QAction::triggered, target, [target, pair] {
        target->setTool(pair.second == ImageView::Tool::Rectangle
                            ? ImageView::Tool::RotatedRectangle
                            : ImageView::Tool::Annulus);
      });
      button->setMenu(menu);
      button->setPopupMode(QToolButton::MenuButtonPopup);
    }
    layout->addWidget(button);
    if (!shared)
      connect(button, &QToolButton::clicked, target, [target, pair] {
        target->setTool(pair.second);
      });
  }
  auto* fit = studioIconButton("fit", QStringLiteral("适应"), rail);
  layout->addWidget(fit);
  connect(fit, &QToolButton::clicked, target, &ImageView::fitImage);
  auto* actual = studioIconButton("actual", QStringLiteral("原始大小 1:1"), rail);
  actual->setObjectName("actualSizeButton");
  actual->setText("1:1");
  actual->setIcon({});
  layout->addWidget(actual);
  connect(actual, &QToolButton::clicked, target, &ImageView::actualSize);
}

void MainWindow::rememberModeLayout() {
  const int mode = session_->workflowMode ? 1 : 0;
  ui_->modeLayouts[mode] = saveState(4);
  ui_->modeViewSplits[mode] = ui_->views->saveState();
  ui_->modeSpatialSplits[mode] = ui_->spatialViews->saveState();
}

void MainWindow::restoreModeLayout() {
  const int mode = session_->workflowMode ? 1 : 0;
  if (!ui_->modeLayouts[mode].isEmpty()) {
    restoreState(ui_->modeLayouts[mode], 4);
    ui_->nodeOutputDock->setVisible(session_->workflowMode);
    ui_->views->restoreState(ui_->modeViewSplits[mode]);
    ui_->spatialViews->restoreState(ui_->modeSpatialSplits[mode]);
  } else if (session_->workflowMode) {
    resizeDocks({ui_->nodeOutputDock, ui_->outputDock}, {290, 485}, Qt::Vertical);
  } else {
    resizeDocks({ui_->outputDock}, {725}, Qt::Vertical);
  }
}

void MainWindow::loadResources(const QString& title,
                               const std::function<void(const std::atomic_bool&)>& operation) {
  if (ui_->loading || ui_->closeAfterLoading) throw LoadingCancelled();
  ui_->loadingCancel = std::make_shared<std::atomic_bool>(false);
  ui_->autoPreview->stop();
  ui_->loading = true;
  updateActions();
  auto finish = [this] {
    ui_->loadingCancel.reset();
    ui_->loading = false;
    updateActions();
    if (ui_->closeAfterLoading) {
      // Let the caller release its staged resources before closeEvent runs.
      QTimer::singleShot(0, this, [this] {
        close();
      });
    }
  };
  try {
    QProgressDialog dialog(title, QStringLiteral("取消"), 0, 0, this);
    dialog.setObjectName("resourceLoadingDialog");
    dialog.setWindowTitle(QStringLiteral("加载资源"));
    dialog.setWindowModality(Qt::WindowModal);
    dialog.setMinimumDuration(150);
    if (auto* button = dialog.findChild<QPushButton*>())
      button->setObjectName("resourceLoadingCancel");
    dialog.setAutoClose(false);
    dialog.setAutoReset(false);
    dialog.setValue(0);
    const auto cancelled = ui_->loadingCancel;
    connect(&dialog, &QProgressDialog::canceled, this, [&dialog, cancelled] {
      cancelled->store(true);
      if (auto* button = dialog.findChild<QPushButton*>()) button->setEnabled(false);
      dialog.setLabelText(QStringLiteral("正在取消，等当前读取结束后保留原工程…"));
      dialog.show();
    });
    auto future = std::async(std::launch::async, [operation, cancelled] {
      operation(*cancelled);
    });
    QEventLoop loop;
    QTimer poll;
    poll.setInterval(10);
    connect(&poll, &QTimer::timeout, &loop, [&] {
      if (future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) loop.quit();
    });
    poll.start();
    loop.exec();
    if (cancelled->load()) throw LoadingCancelled();
    future.get();
  } catch (...) {
    finish();
    throw;
  }
  finish();
}

void MainWindow::setDirty(bool dirty) {
  session_->dirty = dirty;
  if (!dirty && ui_->editHistory && !ui_->restoringEdit) ui_->editHistory->setClean();
  const auto title = session_->projectPath.isEmpty() ? QStringLiteral("未命名工程")
                                                     : QFileInfo(session_->projectPath).fileName();
  setWindowTitle(title + (dirty ? " *" : "") + " — MV Studio");
  ui_->projectCaption->setText(
      title.toHtmlEscaped() +
      QStringLiteral(" &nbsp;<span style='color:%1'>•</span>&nbsp; %2")
          .arg(dirty ? "#b48236" : "#4b9b89",
               dirty                                        ? QStringLiteral("未保存")
               : isBundledSamplePath(session_->projectPath) ? QStringLiteral("示例")
               : session_->projectPath.isEmpty()            ? QStringLiteral("新建未保存")
                                                            : QStringLiteral("已保存")));
}

void MainWindow::log(const QString& text) {
  ui_->logs->appendPlainText(QTime::currentTime().toString("HH:mm:ss.zzz") + "  " + text);
}

void MainWindow::setOperatorStatus(const QString& state, const char* kind, const QString& detail) {
  const auto name = ui_->pendingOperator.isEmpty()
                        ? operatorDefinition(session_->document.parameters.algorithm).name
                        : ui_->pendingOperator;
  const auto text =
      state == QStringLiteral("就绪")
          ? QStringLiteral("算子状态 · 就绪")
          : QStringLiteral("最近运行 · %1 · %2%3")
                .arg(name, state, detail.isEmpty() ? QString() : QStringLiteral("：") + detail);
  ui_->operatorStatusText = text;
  const auto displayed = text + (session_->workflowMode && !ui_->timingText.isEmpty()
                                     ? QStringLiteral(" · ") + ui_->timingText
                                     : QString());
  ui_->operatorStatus->setText(displayed);
  ui_->operatorStatus->setToolTip(
      QStringLiteral("<qt>%1</qt>").arg(displayed.toHtmlEscaped().replace('\n', "<br/>")));
  ui_->operatorStatus->setProperty("state", QString::fromLatin1(kind));
  ui_->operatorStatus->style()->unpolish(ui_->operatorStatus);
  ui_->operatorStatus->style()->polish(ui_->operatorStatus);
  refreshDiagnostics();
}

bool MainWindow::guard(const QString& context, const std::function<void()>& action, bool silent) {
  session_->lastError.clear();
  statusBar()->clearMessage();
  try {
    action();
    return true;
  } catch (const LoadingCancelled&) {
    ui_->taskStatus->setText(QStringLiteral("加载已取消"));
    setOperatorStatus(QStringLiteral("已取消加载"), "idle");
    return false;
  } catch (const std::exception& e) {
    session_->lastError = context + QStringLiteral("失败：") + QString::fromUtf8(e.what());
  } catch (...) {
    session_->lastError = context + QStringLiteral("失败：未知错误");
  }
  log(session_->lastError);
  if (!silent) statusBar()->showMessage(session_->lastError, 15000);
  if (silent) {
    setOperatorStatus(QStringLiteral("报错"), "error", session_->lastError);
    setResultState(QStringLiteral("执行失败"), "error");
    ui_->taskStatus->setText(QStringLiteral("执行失败"));
    ui_->progress->hide();
    updateActions();
  } else if (isVisible() && session_->persistSettings)
    QMessageBox::warning(this, QStringLiteral("操作未完成"), session_->lastError);
  return false;
}

bool MainWindow::confirmDiscard() {
  if (!session_->dirty) return true;
  QMessageBox dialog(QMessageBox::Question, QStringLiteral("保存工程"),
                     QStringLiteral("工程有未保存的更改，是否保存？"),
                     QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, this);
  dialog.setObjectName("unsavedProjectDialog");
  dialog.button(QMessageBox::Save)->setText(QStringLiteral("保存"));
  dialog.button(QMessageBox::Discard)->setText(QStringLiteral("不保存"));
  dialog.button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
  dialog.setDefaultButton(QMessageBox::Save);
  const auto choice = static_cast<QMessageBox::StandardButton>(dialog.exec());
  if (choice == QMessageBox::Cancel) return false;
  if (choice == QMessageBox::Save) {
    chooseSave();
    return !session_->dirty;
  }
  return true;
}

void MainWindow::chooseImage() {
  const int input = session_->activeInputNode();
  if (input < 0 || busy()) return;
  if (multiViewInput(session_->workflow[input])) {
    showStereoImport();
    return;
  }
  if (session_->workflow[input].algorithm == Algorithm::SequenceInput) {
    showStructuredImport();
    return;
  }
  auto paths = QFileDialog::getOpenFileNames(
      this, QStringLiteral("添加图像"), {},
      QStringLiteral("图像 (*.png *.jpg *.jpeg *.bmp *.tif *.tiff);;所有文件 (*)"));
  if (!paths.isEmpty()) {
    guard(
        QStringLiteral("添加输入图像"),
        [&] {
          QVector<SourceData> cells;
          QStringList names;
          loadResources(QStringLiteral("读取输入图像…"), [&](const std::atomic_bool& cancelled) {
            for (const auto& path : paths) {
              if (cancelled.load()) return;
              cells.append(loadSourceData({path}, false, &cancelled));
              names.append(QFileInfo(path).fileName());
            }
          });
          importSourceSamples(cells, names);
        },
        true);
  }
}

void MainWindow::chooseProject() {
  if (busy()) return;
  auto path = QFileDialog::getOpenFileName(this, QStringLiteral("打开工程"), {},
                                           QStringLiteral("MV Studio 工程 (*.mvproj)"));
  if (!path.isEmpty() && confirmDiscard()) {
    openPath(path, true);
  }
}

void MainWindow::chooseSave(bool saveAs) {
  auto path = session_->projectPath;
  if (isBundledSamplePath(path)) {
    path = QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
               .filePath(QFileInfo(path).fileName());
    saveAs = true;
  }
  bool copyOriginalData = session_->copyOriginalDataOnSave;
  if (saveAs || path.isEmpty()) {
    QFileDialog dialog(this, saveAs ? QStringLiteral("另存工程") : QStringLiteral("保存工程"));
    dialog.setObjectName("saveProjectDialog");
    dialog.setOption(QFileDialog::DontUseNativeDialog);
    dialog.setAcceptMode(QFileDialog::AcceptSave);
    dialog.setOption(QFileDialog::DontConfirmOverwrite);
    dialog.setLabelText(QFileDialog::Accept, QStringLiteral("保存"));
    dialog.setLabelText(QFileDialog::Reject, QStringLiteral("取消"));
    dialog.setLabelText(QFileDialog::FileName, QStringLiteral("文件名"));
    dialog.setLabelText(QFileDialog::FileType, QStringLiteral("文件类型"));
    dialog.setLabelText(QFileDialog::LookIn, QStringLiteral("保存到"));
    dialog.setNameFilter(QStringLiteral("MV Studio 工程 (*.mvproj)"));
    dialog.setDefaultSuffix("mvproj");
    dialog.selectFile(path.isEmpty() ? "untitled.mvproj" : path);
    auto* copy = new QCheckBox(QStringLiteral("复制原始数据"), &dialog);
    copy->setObjectName("copyOriginalData");
    copy->setToolTip(
        QStringLiteral("将全部数据、序列及外部资源复制到工程旁的 .data "
                       "目录；迁移时请一起复制。默认仅保存数据引用。"));
    auto* grid = qobject_cast<QGridLayout*>(dialog.layout());
    grid->addWidget(copy, grid->rowCount(), 0, 1, grid->columnCount());
    if (dialog.exec() != QDialog::Accepted) return;
    path = dialog.selectedFiles().value(0);
    copyOriginalData = copy->isChecked();
    if (QFileInfo::exists(path)) {
      QMessageBox overwrite(QMessageBox::Question, QStringLiteral("覆盖工程"),
                            QStringLiteral("工程已存在，是否覆盖？"),
                            QMessageBox::Save | QMessageBox::Cancel, this);
      overwrite.setObjectName("overwriteProjectDialog");
      overwrite.button(QMessageBox::Save)->setText(QStringLiteral("覆盖"));
      overwrite.button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
      overwrite.setDefaultButton(QMessageBox::Cancel);
      if (overwrite.exec() != QMessageBox::Save) return;
    }
  }
  if (!path.isEmpty()) saveTo(path, copyOriginalData);
}

void MainWindow::updateActions() {
  if (!ui_->runAction) return;
  if (ui_->undoAction)
    ui_->undoAction->setEnabled(!ui_->runQueue.active() && !ui_->nodeMoveEdit &&
                                ui_->editHistory->canUndo());
  if (ui_->redoAction)
    ui_->redoAction->setEnabled(!ui_->runQueue.active() && !ui_->nodeMoveEdit &&
                                ui_->editHistory->canRedo());
  QString validation;
  try {
    if (session_->nodeContext() && !session_->workflowMode && session_->selectedStep < 0)
      throw std::runtime_error("节点已删除，请重新选择流程节点");
    if (!session_->nodeContext()) session_->document.parameters.validate();
    if (session_->nodeContext()) {
      workflowOrder(session_->workflowGraph(), true);
    }
  } catch (const std::exception& e) {
    validation = QString::fromUtf8(e.what());
  }
  ui_->parameterPanel->validationLabel()->setText(validation);
  ui_->parameterPanel->validationLabel()->setVisible(!validation.isEmpty());
  const bool explicitInputs =
      std::any_of(session_->workflow.begin(), session_->workflow.end(), [](const Parameters& p) {
        return sourceTool(p.algorithm);
      });
  bool image =
      session_->document.hasImage() &&
      (!explicitInputs || session_->activeInputNode() >= 0 &&
                              session_->trackSamples(true).contains(session_->activeImage));
  int selected = 0;
  for (int row : session_->trackSamples(true))
    selected += session_->images[row].checked;
  ui_->currentRunAction->setEnabled(image && !ui_->loading && !ui_->execution.busy() &&
                                    !ui_->runQueue.active() && validation.isEmpty() &&
                                    (!session_->nodeContext() || !session_->workflow.isEmpty()));
  ui_->autoPreviewAction->setEnabled(!ui_->runQueue.active());
  ui_->runAction->setEnabled(image && selected && !ui_->loading && !ui_->execution.busy() &&
                             !ui_->runQueue.active() && validation.isEmpty() &&
                             (!session_->nodeContext() || !session_->workflow.isEmpty()));
  ui_->singleRunAction->setEnabled(ui_->runAction->isEnabled());
  ui_->saveAction->setEnabled(!busy());
  ui_->saveAsAction->setEnabled(ui_->saveAction->isEnabled());
  ui_->rectangleAction->setEnabled(image && !ui_->runQueue.active());
  ui_->selectAction->setEnabled(image && !ui_->runQueue.active());
  ui_->panAction->setEnabled(image);
  ui_->circleAction->setEnabled(image && !ui_->runQueue.active());
  ui_->clearRoiAction->setEnabled(image && !ui_->runQueue.active());
  ui_->cancelAction->setEnabled(busy());
  ui_->parameterPanel->setEnabled(!ui_->runQueue.active() &&
                                  (!session_->nodeContext() || session_->selectedStep >= 0));
  ui_->library->setEnabled(!ui_->runQueue.active());
  if (ui_->nodeLibrary) ui_->nodeLibrary->setEnabled(!ui_->runQueue.active());
  ui_->workflowView->setEnabled(!ui_->runQueue.active());
  ui_->nodeSearch->setEnabled(!ui_->runQueue.active());
  ui_->workbenchMode->setEnabled(!ui_->runQueue.active());
  ui_->workflowModeButton->setEnabled(!ui_->runQueue.active());
  for (const char* name : {"workbenchModeAction", "workflowModeAction"})
    if (auto* action = findChild<QAction*>(name)) action->setEnabled(!ui_->runQueue.active());
  ui_->view->setRoiEditingEnabled(!ui_->runQueue.active());
  const int input = session_->activeInputNode();
  if (auto* calibration = findChild<QAction*>("cameraCalibrationAction")) {
    calibration->setEnabled(
        !busy() && input >= 0 && session_->workflow[input].algorithm == Algorithm::ImageInput &&
        !multiViewInput(session_->workflow[input]) && !session_->trackSamples().isEmpty());
    calibration->setToolTip(QStringLiteral("使用当前单图输入轨的已选数据进行单目标定"));
  }
  for (const auto& name : {"addImagesAction", "importStereoGroups", "importStructuredSequence"})
    if (auto* action = findChild<QAction*>(name))
      action->setEnabled(
          !busy() && input >= 0 &&
          (QString(name) == "addImagesAction" ||
           QString(name) == "importStereoGroups" && multiViewInput(session_->workflow[input]) ||
           QString(name) == "importStructuredSequence" &&
               session_->workflow[input].algorithm == Algorithm::SequenceInput));
  syncNodeSettings();
  ui_->nodeScope->setEnabled(!ui_->runQueue.active());
  ui_->roiPurpose->setEnabled(!ui_->runQueue.active());
  ui_->workflowOutputChoice->setEnabled(!ui_->runQueue.active());
  ui_->runAction->setToolTip(
      QStringLiteral("运行全部勾选的数据一次（Shift+F5），保留各项 "
                     "ROI，使用当前算子 / 流程参数"));
  syncViewTools();
  refreshDiagnostics();
}

void MainWindow::restoreDefaultLayout() {
  for (int mode = 0; mode < 2; ++mode) {
    ui_->modeLayouts[mode].clear();
    ui_->modeViewSplits[mode].clear();
    ui_->modeSpatialSplits[mode].clear();
  }
  restoreState(ui_->defaultLayout, 4);
  ui_->outputDock->raise();
  ui_->nodeOutputDock->setVisible(session_->workflowMode);
  if (session_->workflowMode)
    resizeDocks({ui_->nodeOutputDock, ui_->outputDock}, {290, 485}, Qt::Vertical);
  ui_->views->setSizes({1, 1});
  ui_->spatialViews->setSizes({1, 1});
  ui_->view->fitImage();
}

void MainWindow::newProject() {
  if (session_->persistSettings && !confirmDiscard()) return;
  stopExecution();
  removeImages(true);
  session_->projectPath.clear();
  session_->copyOriginalDataOnSave = false;
  session_->workflow.clear();
  session_->workflowIds.clear();
  session_->workflowAliases.clear();
  session_->debugNodeId.clear();
  session_->workflowInputs.clear();
  session_->workflowLinks.clear();
  session_->workflowOutput = NodeIndex::Unconnected;
  session_->sharedRanges.clear();
  session_->workbenchRanges = QVector<NodeSettings>(toolSlotCount);
  session_->models.clear();
  session_->workflowPositions.clear();
  ui_->workflowView->setSteps({}, -1);
  session_->selectedStep = -1;
  session_->document.parameters = {};
  session_->workbenchParameters = {};
  session_->result = {};
  setWorkflowMode(true);
  syncParameters();
  resetEditHistory();
  setDirty(false);
  ui_->pendingOperator.clear();
  refreshExecutionTiming(true);
  setOperatorStatus(QStringLiteral("就绪"), "idle");
  setResultState(QStringLiteral("尚未运行"), "idle");
  ui_->taskStatus->setText(QStringLiteral("就绪"));
  updateActions();
}

void MainWindow::stopExecution() {
  const bool wasBusy = busy();
  if (ui_->loadingCancel) ui_->loadingCancel->store(true);
  const bool running = ui_->execution.busy();
  ui_->autoPreview->stop();
  const bool wasBatch = ui_->runQueue.active();
  ui_->runQueue.cancel();
  for (auto& image : session_->images) {
    if (running && image.id == ui_->pendingImage) {
      if (ui_->pendingWorkflow)
        ++image.version;
      else
        ++image.baseVersion;
    }
    if (image.batchState == SampleRunState::Queued || image.batchState == SampleRunState::Running) {
      image.batchState = SampleRunState::Idle;
    }
  }
  ui_->execution.cancel();
  ui_->batchCalibrationDirectory.reset();
  if (wasBatch) {
    refreshInputChoices();
    syncGeometryUi();
  }
  ui_->workflowView->setRunning(NodeIndex::None);
  ui_->pendingImage.clear();
  if (wasBusy) setOperatorStatus(QStringLiteral("已停止"), "idle");
  ui_->progress->hide();
  if (wasBusy) {
    ui_->taskStatus->setText(QStringLiteral("已停止"));
    setResultState(QStringLiteral("已停止"), "stale");
    log(QStringLiteral("已停止当前任务及剩余队列，保留已完成结果。"));
  }
  ui_->view->setRoiEditingEnabled(true);
  refreshFilm();
  updateActions();
}

void MainWindow::showEvent(QShowEvent* event) {
  QMainWindow::showEvent(event);
  enableStudioNativeResize(this);
}

void MainWindow::changeEvent(QEvent* event) {
  QMainWindow::changeEvent(event);
  if (event->type() == QEvent::WindowStateChange && ui_->maximizeButton) {
    ui_->maximizeButton->setIcon(studioIcon(isMaximized() ? "restore" : "maximize"));
    ui_->maximizeButton->setToolTip(isMaximized() ? QStringLiteral("还原窗口")
                                                  : QStringLiteral("最大化"));
  }
}

bool MainWindow::nativeEvent(const QByteArray& type, void* message, long* result) {
  if (handleStudioNativeEvent(this, message, result)) return true;
  return QMainWindow::nativeEvent(type, message, result);
}

void MainWindow::closeEvent(QCloseEvent* event) {
  if (ui_->loading) {
    ui_->closeAfterLoading = true;
    ui_->loadingCancel->store(true);
    event->ignore();
    return;
  }
  ui_->closeAfterLoading = false;
  if (session_->persistSettings && !confirmDiscard()) {
    updateActions();
    event->ignore();
    return;
  }
  stopExecution();
  ui_->execution.shutdown();
  if (session_->persistSettings) {
    rememberModeLayout();
    QSettings s;
    s.setValue("window/geometry", saveGeometry());
    s.setValue("window/layout-v6", saveState(4));
    for (int mode = 0; mode < 2; ++mode) {
      const auto key = QString("window/mode-%1/").arg(mode);
      s.setValue(key + "docks-v6", ui_->modeLayouts[mode]);
      s.setValue(key + "views", ui_->modeViewSplits[mode]);
      s.setValue(key + "spatial", ui_->modeSpatialSplits[mode]);
    }
    if (!session_->workflowMode)
      s.setValue("window/workbenchLibrarySplit", ui_->librarySplit->saveState());
  }
  event->accept();
}
}  // namespace workbench
