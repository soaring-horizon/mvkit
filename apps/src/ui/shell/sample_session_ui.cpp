// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QTimer>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>
#include <stdexcept>

#include "model/input_data.hpp"
#include "model/sample_inputs.hpp"
#include "operators/operator_registry.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/style/appearance.hpp"
#include "ui/style/operator_icons.hpp"
#include "ui/views/image_view.hpp"
#include "ui/views/workflow_view.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "ui/widgets/loading_task.hpp"

namespace workbench {
namespace {
QString imageId() {
  return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

}  // namespace

void MainWindow::storeActive() {
  if (session_->activeImage >= 0 && session_->activeImage < session_->images.size()) {
    session_->images[session_->activeImage].document = session_->document;
    if (session_->nodeContext())
      session_->images[session_->activeImage].document.parameters = session_->workbenchParameters;
    if (!session_->nodeContext()) session_->images[session_->activeImage].result = session_->result;
  }
}

bool MainWindow::activateImage(int index) {
  if ((ui_->execution.busy() || ui_->runQueue.active()) && !ui_->batchSwitch) return false;
  if (index < 0 || index >= session_->images.size()) return false;
  ++ui_->editNavigation;
  ui_->autoPreview->stop();
  storeActive();
  session_->activeImage = index;
  session_->document = session_->images[index].document;
  if ((session_->document.rightImage.CountObj() ||
       !session_->document.structuredFrames.isEmpty()) &&
      !property("captureViewsInitialized").toBool()) {
    setProperty("captureViewsInitialized", true);
    ui_->view2d->setChecked(true);
    ui_->view3d->setChecked(true);
    updateViews();
  }
  if (session_->document.nodeSettings.isEmpty())
    session_->document.nodeSettings.resize(session_->workflow.size());
  session_->document.rangeOverrides.resize(session_->workflow.size());
  session_->document.workbenchRanges.resize(toolSlotCount);
  session_->document.workbenchOverrides.resize(toolSlotCount);
  session_->workbenchParameters = session_->document.parameters;
  if (!session_->nodeContext())
    session_->document.roi = session_->effectiveRange().scope == ScopeMode::Manual
                                 ? session_->effectiveRange().roi
                                 : Roi{};
  if (session_->nodeContext() && !session_->workflow.isEmpty())
    session_->document.parameters =
        session_->workflow[std::clamp(session_->selectedStep, 0, session_->workflow.size() - 1)];
  session_->result = session_->nodeContext() ? session_->images[index].workflowResultVersion ==
                                                       session_->images[index].version
                                                   ? session_->images[index].workflowResult
                                                   : Result{}
                     : session_->images[index].resultVersion == session_->images[index].baseVersion
                         ? session_->images[index].result
                         : Result{};
  ++session_->revision;
  ui_->view->setImage(session_->document.preview);
  ui_->view->setRoi(session_->document.roi);
  ui_->view->setImageName(QFileInfo(session_->document.imagePath).fileName());
  ui_->view->setPixelText(QStringLiteral("Row — · Col — · 原始图像"));
  syncParameters();
  showResult(session_->result);
  if (trainingView()) updateRangeView();
  if (session_->nodeContext()) refreshWorkflow();
  refreshProperties();
  refreshFilm();
  updateActions();
  return true;
}

void MainWindow::activateImageAndRun(int index) {
  if (!activateImage(index)) return;
  // Internal project/batch activation can restore a cache. An explicit
  // thumbnail click is a new inspection and must produce fresh data/time.
  if (session_->nodeContext()) {
    session_->images[index].workflowResult = {};
    ui_->workflowView->resetExecution();
  } else {
    session_->images[index].result = {};
  }
  showResult({});
  refreshExecutionTiming(true);
  run();
}

void MainWindow::installDocument(Document document) {
  session_->debugNodeId.clear();
  QVector<ImageResource> loaded{{imageId(), std::move(document), {}, 0, true}};
  session_->sharedRanges = QVector<NodeSettings>(session_->workflow.size());
  session_->workbenchRanges = QVector<NodeSettings>(toolSlotCount);
  session_->models.clear();
  session_->images.clear();
  ui_->lastSingleImage.clear();
  session_->activeImage = -1;
  session_->document = {};
  session_->result = {};
  session_->projectPath.clear();
  session_->copyOriginalDataOnSave = false;
  session_->images = std::move(loaded);
  normalizeModelOwnership();
  activateImage(0);
  resetEditHistory();
  setDirty(false);
  ui_->pendingOperator.clear();
  refreshExecutionTiming(true);
  setOperatorStatus(QStringLiteral("就绪"), "idle");
  setResultState(QStringLiteral("尚未运行"), "idle");
  ui_->taskStatus->setText(QStringLiteral("就绪"));
}

bool MainWindow::addImages(const QStringList& paths) {
  if (ui_->loading || ui_->execution.busy() || ui_->runQueue.active()) return false;
  return guard(QStringLiteral("添加图像"), [&] {
    QVector<ImageResource> loaded;
    const auto parameters =
        session_->nodeContext() ? session_->workbenchParameters : session_->document.parameters;
    loadResources(QStringLiteral("读取图像及校验像素…"),
                  [&loaded, paths, parameters](const std::atomic_bool& cancelled) {
                    for (const auto& path : paths) {
                      if (cancelled.load()) return;
                      auto doc = loadImage(path);
                      doc.parameters = parameters;
                      loaded.append({imageId(), std::move(doc), {}, 0, true});
                    }
                  });
    if (loaded.isEmpty()) return;
    EditGuard edit(*this, QStringLiteral("添加图像"));
    storeActive();
    for (auto& resource : loaded)
      session_->images.append(std::move(resource));
    activateImage(session_->images.size() - loaded.size());
    setDirty(true);
    log(QStringLiteral("已添加 %1 张图像").arg(loaded.size()));
  });
}

void MainWindow::removeImages(bool clear) {
  if (session_->images.isEmpty() || ui_->execution.busy() || ui_->runQueue.active()) return;
  if (session_->activeInputNode() >= 0) {
    const auto key =
        session_->workflow[session_->activeInputNode()].options.value("binding").toString();
    QVector<int> rows;
    for (int row : session_->trackSamples())
      if (clear || session_->images[row].checked) rows.append(row);
    if (rows.isEmpty() && session_->trackSamples().contains(session_->activeImage))
      rows.append(session_->activeImage);
    SourceData empty;
    empty.sequence =
        session_->workflow[session_->activeInputNode()].algorithm == Algorithm::SequenceInput;
    setSampleInputs(rows, key, empty);
    syncInputTrack();
    return;
  }
  EditGuard edit(*this, QStringLiteral("移除图像"));
  ui_->autoPreview->stop();
  const auto currentParameters = session_->document.parameters;
  storeActive();
  QString active = session_->images[session_->activeImage].id;
  bool selected = false;
  for (const auto& i : session_->images)
    selected |= i.checked;
  for (int i = session_->images.size() - 1; i >= 0; --i)
    if (clear || session_->images[i].checked || (!selected && i == session_->activeImage))
      session_->images.remove(i);
  session_->activeImage = -1;
  session_->document = {};
  session_->document.parameters = currentParameters;
  session_->result = {};
  ++session_->revision;
  if (session_->images.isEmpty()) {
    ui_->view->setImage({});
    showResult({});
    ui_->view->setImageName({});
    ui_->view->setPixelText(QStringLiteral("Row — · Col —"));
    refreshFilm();
    refreshProperties();
    updateActions();
  } else {
    int index = 0;
    for (int i = 0; i < session_->images.size(); ++i)
      if (session_->images[i].id == active) index = i;
    activateImage(index);
  }
  setDirty(true);
}

void MainWindow::selectImages(bool selected) {
  if (ui_->loading || ui_->execution.busy() || ui_->runQueue.active()) return;
  ui_->lastSingleImage.clear();
  for (int row : session_->trackSamples())
    session_->images[row].checked = selected;
  if (std::any_of(session_->workflow.begin(), session_->workflow.end(), [](const Parameters& p) {
        return calibrationTool(p.algorithm);
      }))
    invalidate();
  refreshFilm();
  updateActions();
}

void MainWindow::refreshFilm() {
  auto* filmstrip = ui_->filmstrip;
  const auto visible = session_->trackSamples();
  const int input = session_->activeInputNode();
  const int total = visible.size();
  const auto current = session_->activeImage >= 0 && session_->activeImage < session_->images.size()
                           ? session_->images[session_->activeImage].id
                           : QString();
  const auto [first, last] =
      filmstrip->prepareCards(total, current, visible.indexOf(session_->activeImage));
  auto* contents = filmstrip->cardContents();
  const auto flowGroup = session_->inputGroupNodes();
  const bool judgementConfigured =
      session_->nodeContext()
          ? std::any_of(session_->workflow.begin(), session_->workflow.end(),
                        [&](const Parameters& p) {
                          const int node = int(&p - session_->workflow.constData());
                          return p.algorithm == Algorithm::Judge &&
                                 (session_->activeInputNode() < 0 || flowGroup.contains(node));
                        })
          : session_->document.parameters.algorithm == Algorithm::Judge;
  bool calibrationPoses = false;
  for (int node : flowGroup)
    if ((session_->workflow[node].algorithm == Algorithm::StructuredCalibration ||
         session_->workflow[node].algorithm == Algorithm::StereoCalibration) &&
        input >= 0 && rangeForNode(node).dataA == input)
      calibrationPoses = true;
  const bool locked = ui_->execution.busy() || ui_->runQueue.active();
  int selected = 0;
  for (int row : visible)
    selected += session_->images[row].checked;
  for (int slot = first; slot < last; ++slot) {
    const int i = visible[slot];
    const auto& resource = session_->images[i];
    auto* frame = new QFrame(contents);
    frame->setObjectName("filmFrame");
    frame->setFixedSize(FilmstripWidget::cardWidth, FilmstripWidget::cardHeight);
    frame->move(slot * FilmstripWidget::cardStride, 0);
    auto* box = new QVBoxLayout(frame);
    box->setContentsMargins(0, 0, 0, 0);
    box->setSpacing(3);
    auto* thumb = new QPushButton(frame);
    thumb->setObjectName("thumbnail" + QString::number(i));
    thumb->setProperty("filmPreview", true);
    thumb->setProperty("current", i == session_->activeImage);
    thumb->setProperty("running", resource.id == ui_->pendingImage && ui_->execution.busy());
    SourceData cell;
    if (input >= 0)
      cell = resolveSourceData(i == session_->activeImage ? session_->document : resource.document,
                               session_->workflow[input].options.value("binding").toString());
    QImage thumbnail =
        input >= 0 ? (cell.frames.isEmpty() ? QImage() : makePreview(cell.frames.first()).image)
                   : resource.document.preview;
    if (!cell.views.isEmpty() && cell.frames.size() >= 2) {
      thumbnail = QImage(128, 56, QImage::Format_RGB32);
      thumbnail.fill(Qt::black);
      QPainter painter(&thumbnail);
      painter.drawImage(QRect(0, 0, 63, 56), makePreview(cell.frames[0]).image);
      painter.drawImage(QRect(65, 0, 63, 56), makePreview(cell.frames[1]).image);
      painter.setPen(Qt::white);
      painter.drawText(3, 13, "L");
      painter.drawText(68, 13, "R");
    } else if (input < 0 && resource.document.rightImage.CountObj() &&
               resource.document.structuredFrames.isEmpty()) {
      thumbnail = QImage(128, 56, QImage::Format_RGB32);
      thumbnail.fill(Qt::black);
      QPainter p(&thumbnail);
      p.drawImage(QRect(0, 0, 63, 56), resource.document.preview);
      p.drawImage(QRect(65, 0, 63, 56), resource.document.rightPreview);
      p.setPen(Qt::white);
      p.drawText(3, 13, "L");
      p.drawText(68, 13, "R");
    }
    thumb->setIcon(QIcon(QPixmap::fromImage(thumbnail)));
    thumb->setIconSize(QSize(FilmstripWidget::cardWidth - 12, 56));
    thumb->setFixedHeight(61);
    thumb->setEnabled(!locked);
    thumb->setAccessibleName(
        QStringLiteral("显示图像 %1").arg(QFileInfo(resource.document.imagePath).fileName()));
    thumb->setToolTip(locked ? QStringLiteral("运行期间不能切换图像，请先停止")
                             : QStringLiteral("点击切换并重新处理此图像；下方名称区域独立选择"));
    thumb->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(thumb, &QPushButton::customContextMenuRequested, this, [this, thumb, i](QPoint point) {
      if (busy()) return;
      QMenu menu(thumb);
      if (!session_->images[i].document.structuredFrames.isEmpty() ||
          session_->activeInputNode() >= 0 &&
              session_->workflow[session_->activeInputNode()].algorithm == Algorithm::SequenceInput)
        menu.addAction(QStringLiteral("浏览图像序列…"), this, [this, i] {
          showStructuredSequence(i);
        });
      menu.addAction(QStringLiteral("资源管理…"), this, [this, i] {
        showResourceManager({}, i);
      });
      menu.exec(thumb->mapToGlobal(point));
    });
    DeliveryRecord record;
    record.utc = resource.deliveryUtc;
    record.result = resource.deliveryResult;
    record.current = !record.utc.isEmpty() &&
                     resource.deliveryVersion ==
                         (resource.deliveryWorkflow ? resource.version : resource.baseVersion);
    const bool running = resource.id == ui_->pendingImage && ui_->execution.busy();
    const auto state = deliveryState(record);
    bool judgedNode = !session_->nodeContext();
    if (session_->nodeContext())
      for (int node : flowGroup)
        if (session_->workflow[node].algorithm == Algorithm::Judge &&
            node < record.result.nodeOutputs.size())
          judgedNode |= record.result.nodeOutputs[node].state == NodeState::Success;
    if (session_->nodeContext() && session_->activeInputNode() < 0) judgedNode = true;
    const bool judged = judgementConfigured && judgedNode &&
                        resource.deliveryWorkflow == session_->nodeContext() && !running &&
                        (state == "OK" || state == "NG");
    auto* badge = new QLabel(judged ? state : QString(), thumb);
    badge->setObjectName("sampleVerdict" + QString::number(i));
    badge->setProperty("filmVerdict", true);
    badge->setProperty("state", judged ? state : QString());
    badge->setAttribute(Qt::WA_TransparentForMouseEvents);
    badge->setAccessibleName(judged ? QStringLiteral("检测结果：") + state : QString());
    badge->adjustSize();
    badge->move(3, 3);
    badge->setVisible(judged);
    thumb->setAccessibleDescription(QStringLiteral("处理状态：") +
                                    (running ? QStringLiteral("运行中") : state));
    box->addWidget(thumb);
    auto* selection = new QToolButton(frame);
    selection->setObjectName("imageSelect" + QString::number(i));
    selection->setCheckable(true);
    selection->setChecked(resource.checked);
    selection->setText(resource.document.captureId.isEmpty()
                           ? QFileInfo(resource.document.imagePath).fileName()
                       : !resource.document.captureName.isEmpty()
                           ? resource.document.captureName
                           : QFileInfo(resource.document.imagePath).completeBaseName() + " / " +
                                 QFileInfo(resource.document.rightPath).completeBaseName());
    if (input >= 0 && !cell.paths.isEmpty())
      selection->setText(
          (cell.sequence ? QStringLiteral("%1 帧 · ").arg(cell.frames.size()) : QString()) +
          QFileInfo(cell.paths.first()).fileName());
    const auto caption = selection->text();
    const auto kind = input >= 0 ? (multiViewInput(session_->workflow[input])
                                        ? Algorithm::StereoImage
                                        : session_->workflow[input].algorithm)
                      : !resource.document.structuredFrames.isEmpty() ? Algorithm::SequenceInput
                      : resource.document.rightImage.CountObj()       ? Algorithm::StereoImage
                                                                      : Algorithm::ImageInput;
    selection->setIcon(studioIcon(operatorIconName(kind)));
    selection->setProperty("inputIcon", operatorIconName(kind));
    selection->setProperty(
        "inputBinding",
        input >= 0 ? session_->workflow[input].options["binding"].toString() : QString());
    selection->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    selection->setProperty("batchSelection", true);
    selection->ensurePolished();
    QString visibleCaption = caption;
    if (calibrationPoses) {
      visibleCaption = QStringLiteral("姿态 %1").arg(slot + 1, 2, 10, QChar('0'));
      if (cell.sequence) visibleCaption += QStringLiteral(" · %1帧").arg(cell.frames.size());
    }
    selection->setText(selection->fontMetrics().elidedText(visibleCaption, Qt::ElideMiddle,
                                                           FilmstripWidget::cardWidth - 30));
    selection->setFixedHeight(28);
    selection->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    selection->setAccessibleName(
        QStringLiteral("选择图像 %1").arg(QFileInfo(resource.document.imagePath).fileName()));
    selection->setToolTip(
        (input >= 0 ? session_->nodeNames().value(input) + "\n" : QString()) + caption + "\n" +
        QStringLiteral("点击名称区域选择 / 取消选择，绿色边框表示已选中；不切换当前图像"));
    selection->setEnabled(!locked);
    box->addWidget(selection);
    frame->show();
    connect(thumb, &QPushButton::clicked, this, [this, i] {
      activateImageAndRun(i);
    });
    connect(selection, &QToolButton::toggled, this, [this, i](bool checked) {
      if (i >= session_->images.size() || ui_->execution.busy() || ui_->runQueue.active()) return;
      session_->images[i].checked = checked;
      if (std::any_of(session_->workflow.begin(), session_->workflow.end(),
                      [](const Parameters& p) {
                        return calibrationTool(p.algorithm);
                      }))
        invalidate();
      ui_->lastSingleImage.clear();
      refreshFilm();
      updateActions();
    });
  }
  if (visible.isEmpty()) {
    auto* label = new QLabel(input < 0 ? QStringLiteral("先添加输入节点")
                                       : QStringLiteral("此输入暂无数据 · 点击 + 添加"),
                             contents);
    label->setObjectName("emptySampleHint");
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setAlignment(Qt::AlignCenter);
    auto* emptyLayout = new QVBoxLayout(contents);
    emptyLayout->setContentsMargins(8, 0, 8, 0);
    emptyLayout->addWidget(label);
    label->show();
  }
  filmstrip->countLabel()->setText(QStringLiteral("%1 项 · 已选 %2 项").arg(total).arg(selected));
  if (ui_->spatialView && ui_->depthScaleMode == 1 && !busy()) selectSpatialRaster();
  for (const char* name : {"removeImagesButton", "clearImagesButton", "selectAllImages",
                           "deselectAllImages", "resourceManagerButton"})
    findChild<QPushButton*>(name)->setEnabled(!session_->images.isEmpty() && !locked);
  findChild<QPushButton*>("addImagesButton")->setEnabled(!locked && input >= 0);
  findChild<QPushButton*>("addImagesButton")
      ->setToolTip(input < 0 ? QStringLiteral("先添加输入节点")
                             : QStringLiteral("添加到：") + session_->nodeNames().value(input));
  findChild<QPushButton*>("addImagesButton")
      ->setAccessibleName(input < 0
                              ? QStringLiteral("添加输入数据")
                              : QStringLiteral("添加到：") + session_->nodeNames().value(input));
  if (auto* types = findChild<QToolButton*>("addDataTypesButton"))
    types->setEnabled(!locked && input >= 0);
}

}  // namespace workbench
