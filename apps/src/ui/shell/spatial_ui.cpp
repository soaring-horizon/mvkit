// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include <QAction>
#include <QComboBox>
#include <QCheckBox>
#include <QDialog>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSettings>
#include <QToolButton>
#include <QSplitter>
#include <QTabWidget>
#include <QTableWidget>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "ui/widgets/parameter_spin_box.hpp"
#include "ui/views/model_view.hpp"
#include "ui/widgets/responsive_widgets.hpp"
#include "model/spatial_data.hpp"

#include "model/input_data.hpp"
#include "io/spatial_files.hpp"
#include "operators/spatial_operators.hpp"
#include <QDialogButtonBox>
#include <QFormLayout>

namespace workbench {
bool MainWindow::addStereoPairs(const QStringList& left, const QStringList& right,
                                const QString& calibration) {
  if (busy() || left.isEmpty() || left.size() != right.size()) return false;
  if (calibration.isEmpty() && session_->activeInputNode() >= 0 &&
      multiViewInput(session_->workflow[session_->activeInputNode()]))
    return guard(
        QStringLiteral("添加多视输入"),
        [&] {
          QVector<SourceData> cells;
          QStringList names;
          loadResources(QStringLiteral("读取多视图组…"), [&](const std::atomic_bool& cancelled) {
            for (int i = 0; i < left.size(); ++i) {
              if (cancelled.load()) return;
              cells.append(loadMultiViewData({left[i], right[i]}, {"left", "right"}, &cancelled));
              names.append(QFileInfo(left[i]).completeBaseName() + " / " +
                           QFileInfo(right[i]).completeBaseName());
            }
          });
          if (!importSourceSamples(cells, names)) throw std::runtime_error("未添加输入数据");
        },
        true);
  return guard(QStringLiteral("导入双目图组"), [&] {
    QVector<ImageResource> loaded;
    const auto parameters = session_->workbenchParameters;
    loadResources(QStringLiteral("读取左右图…"), [&loaded, left, right, calibration,
                                                  parameters](const std::atomic_bool& cancelled) {
      const auto artifact =
          calibration.isEmpty() ? QByteArray() : readStereoCalibration(calibration);
      const auto profile = artifact.isEmpty() ? QJsonObject() : stereoCalibration(artifact);
      for (int i = 0; i < left.size(); ++i) {
        if (cancelled.load()) return;
        auto a = loadImage(left[i]), b = loadImage(right[i]);
        if (a.preview.size() != b.preview.size() ||
            a.preview.width() * a.preview.height() > 1000000)
          throw std::runtime_error("左右图须同尺寸，首版每组最多 100 万像素");
        if (a.imagePath == b.imagePath) throw std::runtime_error("左右图不能引用同一个文件");
        for (const auto* image : {&a.image, &b.image}) {
          if (image->Channels() != 1 && image->Channels() != 3)
            throw std::runtime_error("双目图像要求灰度或 RGB");
          for (size_t channel = 0; channel < image->Channels(); ++channel)
            if (image->Type(channel) != mv::MvPixelType::UInt8)
              throw std::runtime_error("双目输入须为原始 byte 图像");
        }
        const auto ca = profile["leftCamera"].toArray(), cb = profile["rightCamera"].toArray();
        if (!artifact.isEmpty() &&
            (a.preview.width() != ca[7].toInt() || a.preview.height() != ca[8].toInt() ||
             b.preview.width() != cb[7].toInt() || b.preview.height() != cb[8].toInt()))
          throw std::runtime_error("图像规格与双目标定不匹配");
        a.captureId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        a.rightPath = b.imagePath;
        a.rightImage = b.image;
        a.rightPreview = b.preview;
        a.rightPixelKey = b.pixelKey;
        a.stereoArtifact = artifact;
        a.captureName = QFileInfo(a.imagePath).completeBaseName() + " / " +
                        QFileInfo(b.imagePath).completeBaseName();
        a.stereoName = QFileInfo(calibration).completeBaseName();
        a.parameters = parameters;
        loaded.append({a.captureId, std::move(a), {}, 0, true});
      }
    });
    EditGuard edit(*this, QStringLiteral("导入双目图组"));
    storeActive();
    const int first = session_->images.size();
    for (auto& resource : loaded)
      session_->images.append(std::move(resource));
    activateImage(first);
    ui_->view2d->setChecked(true);
    ui_->view3d->setChecked(true);
    updateViews();
    setDirty(true);
  });
}

void MainWindow::showStereoImport() {
  if (busy() || session_->activeInputNode() < 0 ||
      !multiViewInput(session_->workflow[session_->activeInputNode()]))
    return;
  auto* dialog = new QDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setModal(true);
  dialog->setObjectName("stereoImageImport");
  dialog->setWindowTitle(QStringLiteral("添加双目图像"));
  dialog->resize(800, 440);
  auto* layout = new QVBoxLayout(dialog);
  auto* guide = new QLabel(QStringLiteral("每行是一组同一时刻的左、右图。请核对配对顺序；"
                                          "标定在流程的“双目校正”节点配置，此处只添加图像。"),
                           dialog);
  guide->setWordWrap(true);
  layout->addWidget(guide);
  auto left = std::make_shared<QStringList>(), right = std::make_shared<QStringList>();
  auto* row = new QHBoxLayout;
  auto* l = new QPushButton(QStringLiteral("选择左图…"), dialog);
  auto* r = new QPushButton(QStringLiteral("选择右图…"), dialog);
  l->setObjectName("chooseStereoLeft");
  r->setObjectName("chooseStereoRight");
  row->addWidget(l);
  row->addWidget(r);
  layout->addLayout(row);
  auto* table = new QTableWidget(dialog);
  table->setColumnCount(2);
  table->setHorizontalHeaderLabels({QStringLiteral("左相机"), QStringLiteral("右相机")});
  table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  layout->addWidget(table, 1);
  auto* status = new QLabel(dialog);
  status->setWordWrap(true);
  layout->addWidget(status);
  auto* buttons = new QHBoxLayout;
  buttons->addStretch();
  auto* apply = new QPushButton(QStringLiteral("导入图组"), dialog);
  apply->setProperty("primary", true);
  apply->setObjectName("addStereoImages");
  auto* cancel = new QPushButton(QStringLiteral("取消"), dialog);
  buttons->addWidget(apply);
  buttons->addWidget(cancel);
  layout->addLayout(buttons);
  auto update = [=] {
    table->setRowCount(std::max(left->size(), right->size()));
    for (int i = 0; i < table->rowCount(); ++i)
      for (int col = 0; col < 2; ++col) {
        auto path = (col ? right : left)->value(i);
        auto* item = new QTableWidgetItem(QFileInfo(path).fileName());
        item->setToolTip(path);
        table->setItem(i, col, item);
      }
    apply->setEnabled(!left->isEmpty() && left->size() == right->size());
    status->setText(QStringLiteral("左图 %1 · 右图 %2 · 标定请在双目校正节点配置")
                        .arg(left->size())
                        .arg(right->size()));
  };
  for (bool isRight : {false, true})
    connect(isRight ? r : l, &QPushButton::clicked, dialog, [=] {
      auto files = QFileDialog::getOpenFileNames(
          dialog, isRight ? QStringLiteral("选择右相机图像") : QStringLiteral("选择左相机图像"), {},
          QStringLiteral("图像 (*.png *.bmp *.tif *.tiff *.jpg)"));
      if (!files.isEmpty()) *(isRight ? right : left) = files;
      update();
    });
  connect(cancel, &QPushButton::clicked, dialog, &QDialog::reject);
  connect(apply, &QPushButton::clicked, dialog, [=] {
    bool installed = false;
    guard(
        QStringLiteral("添加多视输入"),
        [&] {
          QVector<SourceData> cells;
          QStringList names;
          loadResources(QStringLiteral("读取多视图组…"), [&](const std::atomic_bool& cancelled) {
            for (int i = 0; i < left->size(); ++i) {
              if (cancelled.load()) return;
              cells.append(
                  loadMultiViewData({(*left)[i], (*right)[i]}, {"left", "right"}, &cancelled));
              names.append(QFileInfo((*left)[i]).completeBaseName() + " / " +
                           QFileInfo((*right)[i]).completeBaseName());
            }
          });
          installed = importSourceSamples(cells, names);
        },
        true);
    if (installed)
      dialog->accept();
    else
      status->setText(lastError());
  });
  update();
  dialog->show();
}

void MainWindow::setupSpatialUi() {
  if (session_->persistSettings) {
    QSettings settings;
    ui_->depthScaleMode = std::clamp(settings.value("view/depthMode", 0).toInt(), 0, 2);
    const double lower = settings.value("view/depthLowerM", 0).toDouble();
    const double upper = settings.value("view/depthUpperM", 2).toDouble();
    if (std::isfinite(lower) && std::isfinite(upper) && lower < upper && lower >= -1e6 &&
        upper <= 1e6)
      ui_->manualDepthScale = {lower, upper, true};
  }
  ui_->spatialChoice = new QComboBox(ui_->nodeOutputPanel);
  ui_->spatialChoice->setObjectName("spatialOutputChoice");
  ui_->spatialChoice->setToolTip(QStringLiteral("查看具名输出；切换显示不重新计算"));
  auto* layout = qobject_cast<QVBoxLayout*>(ui_->nodeOutputPanel->layout());
  layout->removeWidget(ui_->nodeView);
  ui_->spatialViews = new ViewSplitter(Qt::Horizontal, ui_->nodeOutputPanel);
  ui_->spatialViews->setObjectName("spatialOutputViews");
  ui_->spatialViews->addWidget(ui_->nodeView);
  ui_->nodeModelView = new ModelView(ui_->spatialViews);
  ui_->nodeModelView->setObjectName("nodeModelView");
  ui_->nodeModelView->setCompact(true);
  ui_->spatialViews->addWidget(ui_->nodeModelView);
  layout->addWidget(ui_->spatialViews, 1);
  ui_->nodeModelView->hide();
  ui_->spatialWorkbenchChoice = new QComboBox(ui_->imagePane);
  ui_->spatialWorkbenchChoice->setObjectName("spatialWorkbenchOutput");
  for (bool workbench : {false, true}) {
    auto* parent = workbench ? ui_->views->parentWidget() : ui_->nodeOutputPanel;
    auto* choice = workbench ? ui_->spatialWorkbenchChoice : ui_->spatialChoice;
    auto* header = new SpatialToolbar(choice, parent);
    auto* color = header->color;
    color->setObjectName(workbench ? "spatialWorkbenchColor" : "spatialColor");
    auto* scale = header->scale;
    scale->setObjectName(workbench ? "workbenchDepthScaleButton" : "depthScaleButton");
    scale->setText(QStringLiteral("色阶"));
    scale->setAccessibleName(QStringLiteral("深度色阶范围"));
    if (workbench)
      ui_->workbenchDepthScaleButton = scale;
    else
      ui_->depthScaleButton = scale;
    connect(scale, &QToolButton::clicked, this, [this] {
      const auto key = (session_->workflowMode ? ui_->spatialChoice : ui_->spatialWorkbenchChoice)
                           ->currentData()
                           .toString();
      if (ui_->spatialView && ui_->spatialView->rasters.value(key).semantic == "residual")
        showResidualDisplay();
      else
        showDepthScale();
    });
    auto* legend = header->legend;
    legend->setObjectName(workbench ? "spatialWorkbenchLegend" : "spatialLegend");
    if (workbench) {
      ui_->spatialWorkbenchHeader = header;
      ui_->spatialWorkbenchColor = color;
      ui_->spatialWorkbenchLegend = legend;
    } else {
      ui_->spatialHeader = header;
      ui_->spatialColor = color;
      ui_->spatialLegend = legend;
    }
    qobject_cast<QVBoxLayout*>(parent->layout())->insertWidget(0, header);
    header->hide();
    connect(color, QOverload<int>::of(&QComboBox::activated), this, [this, workbench](int index) {
      const QSignalBlocker block(workbench ? ui_->spatialColor : ui_->spatialWorkbenchColor);
      (workbench ? ui_->spatialColor : ui_->spatialWorkbenchColor)->setCurrentIndex(index);
      selectSpatialRaster();
    });
  }
  for (auto* choice : {ui_->spatialChoice, ui_->spatialWorkbenchChoice}) {
    choice->hide();
    connect(choice, QOverload<int>::of(&QComboBox::activated), this, [this, choice] {
      if (choice == ui_->spatialChoice) {
        QSignalBlocker block(ui_->spatialWorkbenchChoice);
        ui_->spatialWorkbenchChoice->setCurrentIndex(choice->currentIndex());
      } else {
        QSignalBlocker block(ui_->spatialChoice);
        ui_->spatialChoice->setCurrentIndex(choice->currentIndex());
      }
      const int viewed = viewNodeIndex();
      if (viewed >= 0 && viewed < session_->workflow.size() &&
          sourceTool(session_->workflow[viewed].algorithm))
        session_->inputPreviewViews[session_->workflow[viewed].options["binding"].toString()] =
            choice->currentData().toString();
      selectSpatialRaster();
    });
  }
  for (auto* viewer : {ui_->view, ui_->nodeView})
    connect(viewer, &ImageView::pixelPicked, this, [this](int row, int col) {
      if (!ui_->spatialView ||
          activeImageView()->pixelSourceAt(row, col) == ImageView::PixelSource::None)
        return;
      auto* c = session_->workflowMode ? ui_->spatialChoice : ui_->spatialWorkbenchChoice;
      if (c->currentData().toString() == "right") return;
      ui_->modelView->highlightPixel(row, col);
      ui_->nodeModelView->highlightPixel(row, col);
      activeImageView()->setLinkedPixel(row, col);
    });
  for (auto* viewer : {ui_->modelView, ui_->nodeModelView}) {
    viewer->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(viewer, &QWidget::customContextMenuRequested, this, [this, viewer](QPoint at) {
      if (!ui_->spatialView || ui_->spatialView->points.isEmpty() || busy()) return;
      int ordinal = viewer->property("selectedOrdinal").toInt();
      QMenu menu(viewer);
      if (session_->document.parameters.algorithm == Algorithm::CloudMeasure &&
          session_->document.parameters.options.value("mode").toInt() == 1 &&
          !viewPinnedElsewhere() && ordinal >= 1) {
        auto* a = menu.addAction(QStringLiteral("已选点 %1 → 测量 A").arg(ordinal));
        auto* b = menu.addAction(QStringLiteral("已选点 %1 → 测量 B").arg(ordinal));
        for (bool second : {false, true})
          connect(second ? b : a, &QAction::triggered, this, [this, ordinal, second] {
            auto* field =
                findChild<QDoubleSpinBox*>(second ? "geometry_30_pointB" : "geometry_30_pointA");
            if (field) field->setValue(ordinal);
          });
        menu.addSeparator();
      }
      auto* save = menu.addAction(QStringLiteral("导出完整点云 / mm…"));
      connect(save, &QAction::triggered, this, [this] {
        const auto path =
            QFileDialog::getSaveFileName(this, QStringLiteral("导出点云"), "point-cloud.ply",
                                         QStringLiteral("PLY 点云 (*.ply)"));
        if (!path.isEmpty()) exportObservedPointCloud(path);
      });
      menu.exec(viewer->mapToGlobal(at));
    });
  }
  for (auto* viewer : {ui_->modelView, ui_->nodeModelView})
    connect(viewer, &ModelView::pixelPicked, this, [this](int row, int col) {
      if (!ui_->spatialView) return;
      const auto key = ui_->spatialView->rasters.contains("fitResidual") ? QString("fitResidual")
                       : ui_->spatialView->rasters.contains("depth")     ? QString("depth")
                                                                         : QString("left");
      int index = ui_->spatialChoice->findData(key);
      ui_->spatialChoice->setCurrentIndex(index);
      ui_->spatialWorkbenchChoice->setCurrentIndex(index);
      selectSpatialRaster();
      activeImageView()->setLinkedPixel(row, col);
    });
}

void MainWindow::refreshSpatialView(const std::shared_ptr<const SpatialData>& payload) {
  if (!ui_->spatialChoice) return;
  bool keepChoice = ui_->spatialView && payload && ui_->spatialView->primary == payload->primary;
  bool changed = ui_->spatialView != payload;
  ui_->spatialView = payload;
  if (changed) {
    ui_->spatialPreviews.clear();
    auto key = keepChoice ? ui_->spatialChoice->currentData().toString() : QString();
    const int viewed = viewNodeIndex();
    if (viewed >= 0 && viewed < session_->workflow.size() &&
        sourceTool(session_->workflow[viewed].algorithm))
      key = session_->inputPreviewViews.value(
          session_->workflow[viewed].options["binding"].toString(), key);
    for (auto* c : {ui_->spatialChoice, ui_->spatialWorkbenchChoice}) {
      QSignalBlocker block(c);
      c->clear();
      if (payload)
        for (auto it = payload->rasters.begin(); it != payload->rasters.end(); ++it)
          c->addItem(spatialDisplayLabel(*it), it.key());
      int preferred = c->findData(key);
      if (preferred < 0 && payload) preferred = c->findData(payload->primary);
      c->setCurrentIndex(preferred);
      c->setVisible(bool(payload) &&
                    (c == ui_->spatialChoice ? session_->workflowMode : !session_->workflowMode));
    }
    ui_->view->clearLinkedPixel();
    ui_->nodeView->clearLinkedPixel();
  }
  ui_->spatialChoice->setVisible(payload && session_->workflowMode);
  ui_->spatialWorkbenchChoice->setVisible(payload && !session_->workflowMode);
  ui_->spatialHeader->setVisible(payload && session_->workflowMode);
  ui_->spatialWorkbenchHeader->setVisible(payload && !session_->workflowMode);
  ui_->modelView->setProperty("captureView", !session_->document.captureId.isEmpty());
  ui_->nodeModelView->setProperty("captureView", !session_->document.captureId.isEmpty());
  ui_->modelView->setSpatial(payload);
  ui_->nodeModelView->setSpatial(payload);
  if (payload) selectSpatialRaster();
  updateViews();
}

void MainWindow::selectSpatialRaster() {
  if (!ui_->spatialView) return;
  auto* choice = session_->workflowMode ? ui_->spatialChoice : ui_->spatialWorkbenchChoice;
  auto key = choice->currentData().toString();
  if (!ui_->spatialView->rasters.contains(key)) return;
  const auto& r = ui_->spatialView->rasters[key];
  auto* target = activeImageView();
  const auto oldKey = target->property("spatialRaster").toString();
  const bool same = target->property("spatialGroup").toString() == ui_->spatialView->group &&
                    target->property("spatialFrame").toString() == r.frame;
  if (oldKey != key && (oldKey == "right" || key == "right")) {
    target->clearLinkedPixel();
    ui_->modelView->highlightPixel(-1, -1);
    ui_->nodeModelView->highlightPixel(-1, -1);
  }
  target->setProperty("spatialGroup", ui_->spatialView->group);
  target->setProperty("spatialFrame", r.frame);
  target->setProperty("spatialRaster", key);
  const bool intensity = r.semantic == "intensity";
  const bool color =
      (session_->workflowMode ? ui_->spatialColor : ui_->spatialWorkbenchColor)->currentIndex() ==
      0;
  const bool depth = r.semantic == "depth" && r.unit == "m";
  const bool residual = r.semantic == "residual";
  int ready = 0, selected = 0;
  const auto scale = depth && ui_->depthScaleMode != 0
                         ? depthScaleRange(ui_->depthScaleMode, &ready, &selected)
                         : ScalarRange{};
  const auto displayKey =
      key + (color ? "/color" : "/gray") +
      (scale.available ? QString("/%1/%2").arg(scale.lower, 0, 'g', 17).arg(scale.upper, 0, 'g', 17)
                       : QString());
  if (!ui_->spatialPreviews.contains(displayKey)) {
    if (ui_->spatialPreviews.size() >= 24) ui_->spatialPreviews.clear();
    ui_->spatialPreviews[displayKey] = spatialPreview(*ui_->spatialView, key, color, scale);
  }
  auto display = ui_->spatialPreviews[displayKey];
  if (residual) {
    int outside = 0;
    const auto& image = r.image;
    for (const auto& point : ui_->spatialView->points) {
      const auto* row = reinterpret_cast<const float*>(static_cast<const char*>(image.Data()) +
                                                       point.row * image.Stride());
      const bool exceeds = std::abs(row[point.column]) > ui_->residualTolerance;
      outside += exceeds;
      if (ui_->residualOnlyOutside && !exceeds)
        display.image.setPixel(point.column, point.row, qRgba(0, 0, 0, 0));
      else if (exceeds && !ui_->residualOnlyOutside)
        display.image.setPixelColor(point.column, point.row, QColor("#ed476f"));
    }
    display.legend += QStringLiteral(" · |残差| > %1 mm：%2 / %3 点%4")
                          .arg(ui_->residualTolerance, 0, 'g', 6)
                          .arg(outside)
                          .arg(ui_->spatialView->points.size())
                          .arg(ui_->residualOnlyOutside ? QStringLiteral(" · 仅看超差")
                                                        : QStringLiteral(" · 超差为红色"));
    target->setProperty("residualOutsideCount", outside);
    target->setProperty("residualToleranceMM", ui_->residualTolerance);
  }
  for (auto* viewer : {ui_->modelView, ui_->nodeModelView})
    viewer->setResidualDisplay(residual ? display.image : QImage{}, ui_->residualTolerance,
                               ui_->residualOnlyOutside);
  const auto modeLabel = ui_->depthScaleMode == 1   ? QStringLiteral("统一")
                         : ui_->depthScaleMode == 2 ? QStringLiteral("手动")
                                                    : QStringLiteral("自动");
  for (auto* button : {ui_->depthScaleButton, ui_->workbenchDepthScaleButton}) {
    button->setText(residual ? QStringLiteral("残差显示") : modeLabel);
    button->setAccessibleName(residual ? QStringLiteral("残差显示设置")
                                       : QStringLiteral("深度色阶范围"));
    button->setToolTip(
        ui_->depthScaleMode == 1
            ? QStringLiteral("跨组统一：已选 %1 组，当前节点 %2 "
                             "组有有效新结果。%3\n点击调整深度色阶，原始数值和点云保持。")
                  .arg(selected)
                  .arg(ready)
                  .arg(scale.available ? QString() : QStringLiteral("暂用当前自动范围。"))
            : QStringLiteral("深度色阶：%1。点击设置自动、跨组统一或手动 mm 范围。")
                  .arg(modeLabel));
    if (residual)
      button->setToolTip(
          QStringLiteral("设置绝对残差容差；可仅查看超差点。只影响显示，不删除点或重新拟合。"));
  }
  for (auto* header : {ui_->spatialHeader, ui_->spatialWorkbenchHeader})
    static_cast<SpatialToolbar*>(header)->setDisplayModes(intensity, depth, residual);
  for (auto* legend : {ui_->spatialLegend, ui_->spatialWorkbenchLegend}) {
    legend->setText(residual ? display.legend
                    : r.semantic == "reason" && key == "decodeReason"
                        ? QStringLiteral("移动鼠标查看拒绝原因")
                        : display.legend.section(QStringLiteral(" · "), 0, 0));
    legend->setToolTip(display.legend);
  }
  const auto reference = spatialReferenceKey(*ui_->spatialView);
  const auto background = ui_->spatialView->rasters.constFind(reference);
  target->setImage(intensity ? makePreview(r.image).image
                   : background != ui_->spatialView->rasters.cend()
                       ? makePreview(background->image).image
                       : QImage{},
                   same);
  target->setResultImage(intensity ? QImage{} : display.image,
                         intensity ? QPainterPath{} : display.domain);
  target->setPixelText(intensity ? QStringLiteral("Row — · Col — · 原始图像")
                                 : QStringLiteral("Row — · Col — · 结果图像"));
  target->setProperty("spatialColor", color && !intensity);
  target->setProperty("spatialLegend", display.legend);
  target->setProperty("depthScaleMode", ui_->depthScaleMode);
  target->setProperty("depthScaleGroups", ready);
  if (depth) {
    const auto shown = scale.available ? scale : cachedSpatialRange(ui_->spatialView);
    target->setProperty("depthScaleLowerMM", shown.lower * 1000);
    target->setProperty("depthScaleUpperMM", shown.upper * 1000);
  }
  const int viewed = viewNodeIndex();
  const bool calibrationMarks =
      viewed >= 0 && viewed < session_->workflow.size() &&
      session_->workflow[viewed].algorithm == Algorithm::StereoCalibration;
  auto objects = key == "right" && !calibrationMarks
                     ? QVector<ResultObject>{}
                     : (session_->nodeContext() ? session_->resultForNode(viewed).objects
                                                : session_->result.objects);
  if (calibrationMarks) {
    // Keep result-table indices stable while hiding the other camera's marks.
    for (auto& object : objects)
      if (object.type != "Point" ||
          int(object.values.value("cameraIndex")) != (key == "right" ? 1 : 0)) {
        object = {};
        object.type = "Value";
      }
  } else
    objects.erase(std::remove_if(objects.begin(), objects.end(),
                                 [](const ResultObject& object) {
                                   return object.type == "Value" && object.overlay.isEmpty();
                                 }),
                  objects.end());
  target->setResults(objects);
  target->setImageName((r.label == QStringLiteral("左目") || r.label == QStringLiteral("右目"))
                           ? r.label + " · " + QFileInfo(r.frame).fileName()
                           : spatialDisplayLabel(r));
  choice->setToolTip(
      spatialDisplayLabel(r) +
      (r.unit == "m" ? QStringLiteral("\n显示单位 mm；底层 XYZ 图原始单位 m，数据与导出不变。\n")
                     : QString()) +
      ((r.label == QStringLiteral("左目") || r.label == QStringLiteral("右目"))
           ? QStringLiteral(" · 原始相机像素坐标\n视图切换不重新计算\n")
       : key == "right"           ? QStringLiteral(" · 校正右图像素坐标\n不关联左图像素或三维点\n")
       : reference == "depth"     ? QStringLiteral(" · 原始 XYZ 像素坐标\n视图切换不重新计算\n")
       : reference == "reference" ? QStringLiteral(" · 结构光相机像素坐标\n视图切换不重新计算\n")
                                  : QStringLiteral(" · 校正左相机坐标\n视图切换不重新计算\n")) +
      r.frame);
  target->setLayerVisible(ImageView::Layer::Original, true);
  target->setLayerVisible(ImageView::Layer::Processed, !intensity);
  target->setRoiEditingEnabled(session_->document.parameters.algorithm == Algorithm::CloudSelect &&
                               key != "right" && !viewPinnedElsewhere());
  ui_->nodeInputImage = r.image;
  ui_->nodeInputDomain = imageDomainPath(r.image);
  ui_->nodeProcessedImage = {};
}

void MainWindow::showResidualDisplay() {
  auto* dialog = new QDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setObjectName("residualDisplayDialog");
  dialog->setWindowTitle(QStringLiteral("拟合残差显示"));
  auto* layout = new QVBoxLayout(dialog);
  auto* help =
      new QLabel(QStringLiteral("平面残差沿拟合单位法向；球面残差在球外为正、球内为负。\n超差按 "
                                "|残差| > 容差判断，只影响显示，不改变点云、拟合或判定结果。"),
                 dialog);
  help->setWordWrap(true);
  layout->addWidget(help);
  auto* row = new QHBoxLayout;
  row->addWidget(new QLabel(QStringLiteral("绝对残差容差 / mm"), dialog));
  auto* tolerance = new ParameterDoubleSpinBox(dialog);
  tolerance->setObjectName("residualTolerance");
  tolerance->setRange(0, 1e12);
  tolerance->setDecimals(6);
  tolerance->setValue(ui_->residualTolerance);
  tolerance->setKeyboardTracking(false);
  row->addWidget(tolerance);
  layout->addLayout(row);
  auto* only = new QCheckBox(QStringLiteral("仅查看超差点"), dialog);
  only->setObjectName("residualOnlyOutside");
  only->setChecked(ui_->residualOnlyOutside);
  layout->addWidget(only);
  auto* buttons = new QHBoxLayout;
  buttons->addStretch();
  auto* cancel = new QPushButton(QStringLiteral("取消"), dialog);
  auto* apply = new QPushButton(QStringLiteral("应用"), dialog);
  apply->setObjectName("applyResidualDisplay");
  buttons->addWidget(cancel);
  buttons->addWidget(apply);
  layout->addLayout(buttons);
  connect(cancel, &QPushButton::clicked, dialog, &QDialog::reject);
  connect(apply, &QPushButton::clicked, dialog, [this, dialog, tolerance, only] {
    ui_->residualTolerance = tolerance->value();
    ui_->residualOnlyOutside = only->isChecked();
    selectSpatialRaster();
    dialog->accept();
  });
  dialog->setModal(true);
  dialog->resize(440, 210);
  dialog->show();
}

ScalarRange MainWindow::cachedSpatialRange(const std::shared_ptr<const SpatialData>& payload) {
  if (!payload || !payload->rasters.contains("depth") || payload->rasters["depth"].unit != "m" ||
      payload->rasters["depth"].semantic != "depth")
    return {};
  const auto id = quintptr(payload.get());
  auto it = ui_->depthRanges.find(id);
  if (it != ui_->depthRanges.end() && it->data.lock() == payload) return it->range;
  if (ui_->depthRanges.size() > 256) ui_->depthRanges.clear();
  const auto range = spatialRange(*payload, "depth");
  ui_->depthRanges[id] = {payload, range};
  return range;
}

ScalarRange MainWindow::depthScaleRange(int mode, int* ready, int* selected) {
  if (ready) *ready = 0;
  if (selected) *selected = 0;
  if (mode == 2) return ui_->manualDepthScale;
  if (mode == 0 || !session_->nodeContext()) return cachedSpatialRange(ui_->spatialView);
  ScalarRange combined;
  const int index = viewNodeIndex();
  if (index < 0 || index >= session_->workflow.size()) return {};
  for (const auto& resource : session_->images) {
    if (!resource.checked || resource.document.captureId.isEmpty()) continue;
    if (selected) ++*selected;
    if (resource.workflowResultVersion != resource.version ||
        index >= resource.workflowResult.nodeOutputs.size())
      continue;
    const auto& node = resource.workflowResult.nodeOutputs[index];
    if (node.state != NodeState::Success ||
        node.parameters.algorithm != session_->workflow[index].algorithm || !node.spatial ||
        node.spatial->group != resource.document.captureId)
      continue;
    const auto range = cachedSpatialRange(node.spatial);
    if (!range.available) continue;
    if (ready) ++*ready;
    if (!combined.available)
      combined = range;
    else {
      combined.lower = std::min(combined.lower, range.lower);
      combined.upper = std::max(combined.upper, range.upper);
    }
  }
  return combined;
}

void MainWindow::showDepthScale() {
  if (!ui_->spatialView) return;
  auto* dialog = new QDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setObjectName("depthScaleDialog");
  dialog->setWindowTitle(QStringLiteral("深度色阶"));
  dialog->resize(480, 300);
  auto* layout = new QVBoxLayout(dialog);
  auto* hint = new QLabel(
      QStringLiteral(
          "只调整深度图的显示范围；原始 m "
          "数值、点云、选点与测量保持不变。超出色阶的有效点使用端点颜色，域外保持透明。"),
      dialog);
  hint->setWordWrap(true);
  layout->addWidget(hint);
  auto* form = new QFormLayout;
  auto* mode = new QComboBox(dialog);
  mode->setObjectName("depthScaleMode");
  mode->addItems({QStringLiteral("当前自动"), QStringLiteral("跨组统一 · 已选有效结果"),
                  QStringLiteral("手动固定")});
  mode->setCurrentIndex(ui_->depthScaleMode);
  form->addRow(QStringLiteral("范围模式"), mode);
  auto field = [&](const QString& title, const char* name, double value) {
    auto* f = new ParameterDoubleSpinBox(dialog);
    f->setObjectName(name);
    f->setRange(-1e9, 1e9);
    f->setDecimals(3);
    f->setValue(value * 1000);
    f->setKeyboardTracking(false);
    f->setButtonSymbols(QAbstractSpinBox::NoButtons);
    form->addRow(title, f);
    return f;
  };
  auto* lower = field(QStringLiteral("下限 / mm"), "depthScaleLower", ui_->manualDepthScale.lower);
  auto* upper = field(QStringLiteral("上限 / mm"), "depthScaleUpper", ui_->manualDepthScale.upper);
  layout->addLayout(form);
  auto* useCurrent = new QPushButton(QStringLiteral("用当前深度范围转为手动"), dialog);
  useCurrent->setObjectName("depthScaleUseCurrent");
  layout->addWidget(useCurrent);
  auto* status = new QLabel(dialog);
  status->setObjectName("depthScaleStatus");
  status->setWordWrap(true);
  layout->addWidget(status);
  auto refresh = [=] {
    const bool manual = mode->currentIndex() == 2;
    lower->setEnabled(manual);
    upper->setEnabled(manual);
    useCurrent->setEnabled(cachedSpatialRange(ui_->spatialView).available);
    if (manual) {
      status->setText(QStringLiteral(
          "固定范围用于所有采集组及双目/结构光深度图；更换图像或切换工作流/工作台后保持。"));
      return;
    }
    int ready = 0, selected = 0;
    const auto range = depthScaleRange(mode->currentIndex(), &ready, &selected);
    if (range.available) {
      lower->setValue(range.lower * 1000);
      upper->setValue(range.upper * 1000);
    }
    status->setText(
        mode->currentIndex() == 1
            ? QStringLiteral("已选 %1 组，其中 %2 "
                             "组在当前观察节点有有效新结果。未运行、过期、失败及空结果不参与；新增"
                             "有效结果后统一范围会更新。%3")
                  .arg(selected)
                  .arg(ready)
                  .arg(range.available ? QString()
                                       : QStringLiteral("暂无可用组，暂用当前自动范围。"))
            : QStringLiteral("按当前深度图的有效像素自动取范围；无效域与非有限值不参与。"));
  };
  auto previousMode = std::make_shared<int>(mode->currentIndex());
  auto manualValues = std::make_shared<QPair<double, double>>(lower->value(), upper->value());
  connect(mode, QOverload<int>::of(&QComboBox::currentIndexChanged), dialog, [=](int value) {
    if (*previousMode == 2) *manualValues = {lower->value(), upper->value()};
    if (value == 2) {
      lower->setValue(manualValues->first);
      upper->setValue(manualValues->second);
    }
    *previousMode = value;
    refresh();
  });
  for (auto* control : {lower, upper})
    connect(control, QOverload<double>::of(&QDoubleSpinBox::valueChanged), dialog, [=] {
      if (mode->currentIndex() == 2) refresh();
    });
  connect(useCurrent, &QPushButton::clicked, dialog, [=] {
    const auto range = cachedSpatialRange(ui_->spatialView);
    if (!range.available) return;
    mode->setCurrentIndex(2);
    lower->setValue(range.lower * 1000);
    upper->setValue(range.upper * 1000);
    if (lower->value() == upper->value()) {
      lower->setValue(lower->value() - .001);
      upper->setValue(upper->value() + .001);
    }
  });
  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dialog);
  buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("应用"));
  buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
  layout->addWidget(buttons);
  connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
  connect(buttons, &QDialogButtonBox::accepted, dialog, [=] {
    if (mode->currentIndex() == 2 && lower->value() >= upper->value()) {
      status->setText(QStringLiteral("下限必须小于上限，尚未更改色阶。"));
      return;
    }
    ui_->depthScaleMode = mode->currentIndex();
    if (ui_->depthScaleMode == 2)
      ui_->manualDepthScale = {lower->value() / 1000, upper->value() / 1000, true};
    if (session_->persistSettings) {
      QSettings settings;
      settings.setValue("view/depthMode", ui_->depthScaleMode);
      settings.setValue("view/depthLowerM", ui_->manualDepthScale.lower);
      settings.setValue("view/depthUpperM", ui_->manualDepthScale.upper);
    }
    ui_->spatialPreviews.clear();
    selectSpatialRaster();
    dialog->accept();
  });
  refresh();
  dialog->show();
}

bool MainWindow::exportObservedPointCloud(const QString& path) {
  if (busy()) return false;
  return guard(QStringLiteral("导出点云"), [&] {
    if (!(ui_->spatialView &&
          ui_->spatialView->group == (session_->document.captureId.isEmpty()
                                          ? session_->document.imagePath
                                          : session_->document.captureId) &&
          session_->activeImage >= 0 &&
          session_->images[session_->activeImage].workflowResultVersion ==
              session_->images[session_->activeImage].version)) {
      throw std::runtime_error("请先运行当前流程并查看有效点云");
    }
    savePointCloud(*ui_->spatialView, path);
    log(QStringLiteral("点云已导出（mm，完整有效点）：") + path);
  });
}
}  // namespace workbench
