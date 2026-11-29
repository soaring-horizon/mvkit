// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonArray>
#include <QLabel>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabBar>
#include <QUuid>
#include <QVBoxLayout>
#include <cmath>

#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "ui/widgets/parameter_spin_box.hpp"
#include "ui/widgets/parameter_grid.hpp"
#include "operators/range_model.hpp"
#include "ui/widgets/source_choice.hpp"
#include "ui/views/workflow_view.hpp"

#include "model/input_data.hpp"
#include "model/workflow_ports.hpp"

namespace workbench {
namespace {
bool matching(Algorithm a) {
  return a == Algorithm::ShapeMatch || a == Algorithm::NccMatch;
}

QString id() {
  return QUuid::createUuid().toString(QUuid::WithoutBraces);
}
}  // namespace

bool MainWindow::trainingView() const {
  return ui_->matchingTabs && matching(session_->document.parameters.algorithm) &&
         ui_->matchingTabs->currentIndex() == 1 &&
         (!session_->nodeContext() || session_->selectedStep >= 0);
}

void MainWindow::applyTrainedModels(const Result& result) {
  for (const auto& trained : result.trainedModels)
    for (auto& m : session_->models)
      if (m.id == trained.id) m = trained;
  ui_->runQueue.applyTrainedModels(result.trainedModels);
}

void MainWindow::rangeChanged(bool modelChange) {
  if (session_->syncing) return;
  const int i = session_->nodeContext() ? session_->selectedStep
                                        : int(session_->document.parameters.algorithm);
  const bool overridden = session_->nodeContext() ? session_->document.rangeOverrides.value(i)
                                                  : session_->document.workbenchOverrides.value(i);
  if (modelChange) {
    const auto changed = session_->effectiveRange().modelId;
    auto invalidatePose = [&](NodeSettings& range, const Document* image) {
      if (range.poseSource < 0) return;
      const auto source = image && image->rangeOverrides.value(range.poseSource)
                              ? image->nodeSettings.value(range.poseSource)
                              : session_->sharedRanges.value(range.poseSource);
      if (source.modelId == changed) {
        const auto* m = findModel(session_->models, changed);
        if (!m || range.referenceModelKey.isEmpty() || range.referenceModelKey != modelBuildKey(*m))
          range.poseReferenceSet = false;
      }
    };
    for (auto& range : session_->sharedRanges)
      invalidatePose(range, nullptr);
    for (auto& image : session_->images)
      for (auto& range : image.document.nodeSettings)
        invalidatePose(range, &image.document);
    for (auto& range : session_->document.nodeSettings)
      invalidatePose(range, &session_->document);
  }
  if (modelChange || !overridden)
    for (auto& image : session_->images) {
      if (session_->nodeContext())
        ++image.version;
      else
        ++image.baseVersion;
    }
  if (!session_->nodeContext())
    session_->document.roi = session_->effectiveRange().scope == ScopeMode::Manual
                                 ? session_->effectiveRange().roi
                                 : Roi{};
  invalidate();
  setDirty(true);
  syncNodeSettings();
  syncGeometryUi();
  updateRangeView();
  refreshProperties();
  if (session_->nodeContext()) refreshWorkflow();
}

void MainWindow::setReferenceImage(const QString& path, int resource) {
  EditGuard edit(*this, QStringLiteral("设置模板参考"));
  if (ui_->runQueue.active() || !matching(session_->document.parameters.algorithm)) return;
  guard(
      QStringLiteral("设置参考图像"),
      [&] {
        auto reference = resource >= 0    ? session_->images[resource].document
                         : path.isEmpty() ? session_->document
                                          : loadImage(path);
        if (!reference.hasImage()) throw std::runtime_error("请先载入参考图像");
        auto* m = session_->currentModel();
        if (!m) {
          ModelResource model;
          model.id = id();
          model.name = QStringLiteral("%1模板 %2")
                           .arg(session_->document.parameters.algorithm == Algorithm::ShapeMatch
                                    ? QStringLiteral("轮廓")
                                    : QStringLiteral("灰度"))
                           .arg(session_->models.size() + 1);
          model.algorithm = session_->document.parameters.algorithm;
          model.independent = !session_->nodeContext();
          session_->models.append(model);
          session_->editableRange().modelId = model.id;
          m = &session_->models.last();
        }
        m->referenceImage = reference.image;
        m->artifactOnly = false;
        m->preview = reference.preview;
        m->referencePath = reference.imagePath;
        m->trainingRoi = path.isEmpty()
                             ? Roi{}
                             : Roi{RoiKind::Rectangle,
                                   QRectF(0, 0, m->preview.width() - 1, m->preview.height() - 1)};
        m->exclusions.clear();
        m->artifact.clear();
        m->artifactKey.clear();
        m->outline = {};
        ui_->matchingTabs->setCurrentIndex(1);
        ui_->roiPurpose->setCurrentIndex(0);
        rangeChanged(true);
      },
      true);
}

bool MainWindow::importTemplate(const QString& path) {
  EditGuard edit(*this, QStringLiteral("加载模板"));
  if (ui_->runQueue.active() || !matching(session_->document.parameters.algorithm) ||
      (session_->nodeContext() && session_->selectedStep < 0))
    return false;
  return guard(
      QStringLiteral("加载模板"),
      [&] {
        auto model = loadTemplateFile(path, session_->document.parameters.algorithm);
        model.independent = !session_->nodeContext();
        session_->document.parameters.angleStart = model.angleStart;
        session_->document.parameters.angleExtent = model.angleExtent;
        session_->document.parameters.options.remove("scaleMin");
        session_->document.parameters.options.remove("scaleMax");
        if (session_->nodeContext())
          session_->workflow[session_->selectedStep] = session_->document.parameters;
        session_->editableRange().modelId = model.id;
        session_->models.append(std::move(model));
        ui_->matchingTabs->setCurrentIndex(0);
        syncParameters();
        rangeChanged(true);
        log(QStringLiteral("已加载模板：") + path);
      },
      true);
}

bool MainWindow::exportTemplate(const QString& path, bool nativeModel) {
  return guard(
      QStringLiteral("保存模板"),
      [&] {
        const auto* model = session_->currentModel();
        if (!model) throw std::runtime_error("请先选择有效模板");
        saveTemplateFile(*model, path, nativeModel);
        log(QStringLiteral("已保存模板：") + path);
      },
      true);
}

void MainWindow::buildRangeUi(QVBoxLayout* layout, QWidget* parent) {
  ui_->matchingTabs = new QTabBar(parent);
  ui_->matchingTabs->setObjectName("matchingTabs");
  ui_->matchingTabs->addTab(QStringLiteral("查找"));
  ui_->matchingTabs->addTab(QStringLiteral("模板"));
  layout->addWidget(ui_->matchingTabs);
  connect(ui_->matchingTabs, &QTabBar::currentChanged, this, [this] {
    if (session_->syncing) return;
    ui_->roiPurpose->setCurrentIndex(0);
    syncNodeSettings();
    updateRangeView();
  });
  ui_->modelChoice = new QComboBox(parent);
  ui_->modelChoice->setObjectName("modelChoice");
  ui_->templateFileActions = new QWidget(parent);
  auto* files = new QHBoxLayout(ui_->templateFileActions);
  files->setContentsMargins(0, 0, 0, 0);
  ui_->loadTemplate = new QPushButton(QStringLiteral("加载"), ui_->templateFileActions);
  ui_->saveTemplate = new QPushButton(QStringLiteral("保存"), ui_->templateFileActions);
  ui_->loadTemplate->setToolTip(QStringLiteral("加载模板文件，直接用于查找"));
  ui_->saveTemplate->setToolTip(QStringLiteral("保存当前训练产物为独立模板文件"));
  ui_->loadTemplate->setObjectName("loadTemplateFile");
  ui_->saveTemplate->setObjectName("saveTemplateFile");
  files->addWidget(ui_->modelChoice, 1);
  files->addWidget(ui_->loadTemplate);
  files->addWidget(ui_->saveTemplate);
  layout->addWidget(ui_->templateFileActions);
  connect(ui_->loadTemplate, &QPushButton::clicked, this, [this] {
    const auto path = QFileDialog::getOpenFileName(
        this, QStringLiteral("加载匹配模板"), {},
        QStringLiteral("匹配模板 (*.mvtemplate *.mvmodel);;所有文件 (*)"));
    if (!path.isEmpty()) importTemplate(path);
  });
  connect(ui_->saveTemplate, &QPushButton::clicked, this, [this] {
    QString filter = QStringLiteral("Studio 模板 (*.mvtemplate)");
    auto path =
        QFileDialog::getSaveFileName(this, QStringLiteral("保存匹配模板"), {},
                                     filter + QStringLiteral(";;SDK 模型 (*.mvmodel)"), &filter);
    if (path.isEmpty()) return;
    const auto suffix = QFileInfo(path).suffix().toLower();
    const bool native = suffix == "mvmodel" || (suffix != "mvtemplate" && filter.startsWith("SDK"));
    if (QFileInfo(path).suffix().isEmpty()) path += native ? ".mvmodel" : ".mvtemplate";
    exportTemplate(path, native);
  });
  connect(ui_->modelChoice, QOverload<int>::of(&QComboBox::activated), this, [this](int row) {
    EditGuard edit(*this, QStringLiteral("选择模板"));
    session_->editableRange().modelId = ui_->modelChoice->itemData(row).toString();
    rangeChanged(true);
  });
  ui_->rangePanel = new QWidget(parent);
  ui_->rangePanel->setObjectName("rangeBindingPanel");
  auto* form = new RangeForm(ui_->rangePanel);
  form->setContentsMargins(0, 0, 0, 0);
  form->setVerticalSpacing(8);
  form->setSizeConstraint(QLayout::SetMinimumSize);
  ui_->nodeInput = new SourceChoice(ui_->rangePanel);
  ui_->nodeInput->setObjectName("nodeInputSource");
  form->addRow(QStringLiteral("图像"), ui_->nodeInput);
  connect(ui_->nodeInput, QOverload<int>::of(&QComboBox::activated), this, [this](int row) {
    if (ui_->nodeInput->itemData(row).toInt() < 0)
      selectWorkflowInput(session_->selectedStep, ui_->nodeInput->itemData(row).toInt());
    else
      bindNamedInput(session_->selectedStep, "Image", ui_->nodeInput->itemData(row).toInt(),
                     ui_->nodeInput->itemData(row, Qt::UserRole + 1).toString());
  });
  ui_->nodeScope = new QComboBox(ui_->rangePanel);
  ui_->nodeScope->setObjectName("nodeScope");
  form->addRow(QStringLiteral("作用范围"), ui_->nodeScope);
  ui_->nodeScope->setToolTip(
      QStringLiteral("沿用输入定义域，或使用手绘范围/上游区域；不会隐式恢复整图"));
  connect(ui_->nodeScope, QOverload<int>::of(&QComboBox::activated), this,
          &MainWindow::changeNodeScope);
  ui_->regionInput = new SourceChoice(ui_->rangePanel);
  ui_->regionInput->setObjectName("regionInputSource");
  form->addRow(QStringLiteral("区域来源"), ui_->regionInput);
  connect(ui_->regionInput, QOverload<int>::of(&QComboBox::activated), this, [this](int row) {
    EditGuard edit(*this, QStringLiteral("选择区域来源"));
    if (session_->nodeContext() && session_->selectedStep >= 0 &&
        ui_->regionInput->itemData(row).toInt() >= 0) {
      bindNamedInput(session_->selectedStep, "Region", ui_->regionInput->itemData(row).toInt(),
                     ui_->regionInput->itemData(row, Qt::UserRole + 1).toString());
      return;
    }
    session_->editableRange().regionSource = ui_->regionInput->itemData(row).toInt();
    rangeChanged();
  });
  ui_->positionMode = new QComboBox(ui_->rangePanel);
  ui_->positionMode->setObjectName("rangePositionMode");
  ui_->positionMode->addItems({QStringLiteral("固定位置"), QStringLiteral("跟随定位")});
  form->addRow(QStringLiteral("位置"), ui_->positionMode);
  connect(ui_->positionMode, QOverload<int>::of(&QComboBox::activated), this, [this](int row) {
    EditGuard edit(*this, QStringLiteral("选择定位来源"));
    auto& s = session_->editableRange();
    s.poseSource = row ? -2 : -1;
    s.inputs.remove("Match");
    s.poseReferenceSet = false;
    rangeChanged();
  });
  ui_->poseInput = new SourceChoice(ui_->rangePanel);
  ui_->poseInput->setObjectName("rangePoseSource");
  form->addRow(QStringLiteral("定位来源"), ui_->poseInput);
  connect(ui_->poseInput, QOverload<int>::of(&QComboBox::activated), this, [this](int row) {
    EditGuard edit(*this, QStringLiteral("选择定位来源"));
    if (session_->nodeContext() && session_->selectedStep >= 0 &&
        ui_->poseInput->itemData(row).toInt() >= 0) {
      bindNamedInput(session_->selectedStep, "Match", ui_->poseInput->itemData(row).toInt(),
                     ui_->poseInput->itemData(row, Qt::UserRole + 1).toString());
      return;
    }
    auto& s = session_->editableRange();
    s.poseSource = ui_->poseInput->itemData(row).toInt();
    s.poseReferenceSet = false;
    rangeChanged();
  });
  ui_->poseIteration = new QComboBox(ui_->rangePanel);
  ui_->poseIteration->setObjectName("poseIterationMode");
  ui_->poseIteration->addItems({QStringLiteral("指定实例"), QStringLiteral("逐个匹配目标")});
  form->addRow(QStringLiteral("处理方式"), ui_->poseIteration);
  connect(ui_->poseIteration, QOverload<int>::of(&QComboBox::activated), this, [this](int index) {
    if (session_->syncing || ui_->runQueue.active()) return;
    EditGuard edit(*this, QStringLiteral("修改定位迭代方式"));
    session_->editableRange().iteratePose = index == 1;
    rangeChanged();
  });
  ui_->poseInstance = new ParameterSpinBox(ui_->rangePanel);
  ui_->poseInstance->setObjectName("poseInstance");
  ui_->poseInstance->setRange(1, 100);
  form->addRow(QStringLiteral("定位实例"), ui_->poseInstance);
  connect(ui_->poseInstance, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int value) {
    if (!session_->syncing) {
      EditGuard edit(*this, QStringLiteral("修改定位实例"));
      auto& s = session_->editableRange();
      s.poseInstance = value - 1;
      s.poseReferenceSet = false;
      rangeChanged();
    }
  });
  ui_->referencePose = new QPushButton(QStringLiteral("使用当前定位作为参考"), ui_->rangePanel);
  ui_->referencePose->setObjectName("setReferencePose");
  form->addRow(ui_->referencePose);
  connect(ui_->referencePose, &QPushButton::clicked, this, [this] {
    EditGuard edit(*this, QStringLiteral("设置定位参考"));
    const auto s = session_->effectiveRange();
    const auto& flow = session_->images[session_->activeImage].workflowResult;
    if (session_->images[session_->activeImage].workflowResultVersion !=
        session_->images[session_->activeImage].version)
      return;
    if (s.poseSource < 0 || s.poseSource >= flow.nodeOutputs.size() ||
        s.poseInstance >= flow.nodeOutputs[s.poseSource].objects.size()) {
      setOperatorStatus(QStringLiteral("缺少定位结果"), "error",
                        QStringLiteral("先连接并运行定位节点，再设置参考"));
      return;
    }
    const auto pose = flow.nodeOutputs[s.poseSource].objects[s.poseInstance];
    auto& setting = session_->editableRange();
    setting.referencePosition = pose.center;
    setting.referenceAngle = pose.angle;
    setting.referenceScale = pose.values.value("scale", 1.);
    setting.poseReferenceSet = true;
    setting.referenceSize = session_->document.preview.size();
    if (!s.referencePixelKey.isEmpty() && s.referencePixelKey != session_->document.pixelKey) {
      setting.roi = {};
      setting.exclusions.clear();
      setting.scope = ScopeMode::Manual;
    }
    setting.referencePixelKey = session_->document.pixelKey;
    setting.referenceModelKey = flow.nodeOutputs[s.poseSource].modelKey;
    rangeChanged();
  });
  layout->insertWidget(1, ui_->rangePanel);
  ui_->rangeOverride = new QCheckBox(QStringLiteral("此图独立设置"), parent);
  ui_->rangeOverride->setObjectName("rangeOverride");
  ui_->restoreRange = new QPushButton(QStringLiteral("恢复节点共用范围"), parent);
  ui_->restoreRange->setObjectName("restoreSharedRange");
  auto* ownership = new QHBoxLayout;
  ownership->addWidget(ui_->rangeOverride);
  ownership->addWidget(ui_->restoreRange, 1);
  layout->addLayout(ownership);
  connect(ui_->rangeOverride, &QCheckBox::toggled, this, [this](bool enabled) {
    if (session_->syncing) return;
    EditGuard edit(*this, QStringLiteral("切换范围归属"));
    const auto current = session_->effectiveRange();
    const int i = session_->nodeContext() ? session_->selectedStep
                                          : int(session_->document.parameters.algorithm);
    if (session_->nodeContext()) {
      session_->document.nodeSettings.resize(session_->workflow.size());
      session_->document.rangeOverrides.resize(session_->workflow.size());
      session_->document.rangeOverrides[i] = enabled;
      if (enabled) session_->document.nodeSettings[i] = current;
    } else {
      session_->document.workbenchRanges.resize(toolSlotCount);
      session_->document.workbenchOverrides.resize(toolSlotCount);
      session_->document.workbenchOverrides[i] = enabled;
      if (enabled) session_->document.workbenchRanges[i] = current;
    }
    rangeChanged();
  });
  connect(ui_->restoreRange, &QPushButton::clicked, this, [this] {
    ui_->rangeOverride->setChecked(false);
  });
  ui_->templatePanel = new QWidget(parent);
  ui_->templatePanel->setObjectName("modelTrainingPanel");
  auto* training = new QVBoxLayout(ui_->templatePanel);
  training->setContentsMargins(0, 0, 0, 0);
  training->setSpacing(8);
  training->setAlignment(Qt::AlignTop);
  training->setSizeConstraint(QLayout::SetMinimumSize);
  ui_->referenceInfo = new QLabel(ui_->templatePanel);
  ui_->referenceInfo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  training->addWidget(ui_->referenceInfo);
  ui_->referenceChoice = new QComboBox(ui_->templatePanel);
  ui_->referenceChoice->setObjectName("referenceImageChoice");
  training->addWidget(ui_->referenceChoice);
  auto* useCurrent = new QPushButton(QStringLiteral("使用所选图像作为参考"), ui_->templatePanel);
  useCurrent->setObjectName("useCurrentReference");
  training->addWidget(useCurrent);
  connect(useCurrent, &QPushButton::clicked, this, [this] {
    int index = ui_->referenceChoice->currentData().toInt();
    if (index >= 0 && index < session_->images.size()) setReferenceImage({}, index);
  });
  auto* import = new QPushButton(QStringLiteral("导入参考图像…"), ui_->templatePanel);
  import->setObjectName("importReference");
  training->addWidget(import);
  connect(import, &QPushButton::clicked, this, [this] {
    const auto path =
        QFileDialog::getOpenFileName(this, QStringLiteral("导入参考图像"), {},
                                     QStringLiteral("图像 (*.png *.jpg *.bmp *.tif *.tiff)"));
    if (!path.isEmpty()) setReferenceImage(path);
  });
  auto* trainingParameters = ui_->trainingParameters = new ParameterGrid(ui_->templatePanel);
  ui_->shapeMode = new QComboBox(trainingParameters);
  ui_->shapeMode->setObjectName("shapeScaleMode");
  ui_->shapeMode->addItems({QStringLiteral("固定尺寸"), QStringLiteral("等比例缩放")});
  ui_->buildStart = new ParameterDoubleSpinBox(trainingParameters);
  ui_->buildExtent = new ParameterDoubleSpinBox(trainingParameters);
  ui_->buildScaleMin = new ParameterDoubleSpinBox(trainingParameters);
  ui_->buildScaleMax = new ParameterDoubleSpinBox(trainingParameters);
  ui_->buildStart->setObjectName("modelBuildStart");
  ui_->buildExtent->setObjectName("modelBuildExtent");
  ui_->buildStart->setRange(-180, 180);
  ui_->buildExtent->setRange(0, 360);
  for (auto* box : {ui_->buildStart, ui_->buildExtent}) {
    box->setDecimals(1);
    box->setKeyboardTracking(false);
    box->setButtonSymbols(QAbstractSpinBox::NoButtons);
  }
  ui_->buildScaleMin->setObjectName("modelBuildScaleMin");
  ui_->buildScaleMax->setObjectName("modelBuildScaleMax");
  for (auto* box : {ui_->buildScaleMin, ui_->buildScaleMax}) {
    box->setDecimals(4);
    box->setRange(.0001, 1e6);
    box->setSingleStep(.01);
    box->setKeyboardTracking(false);
    box->setButtonSymbols(QAbstractSpinBox::NoButtons);
  }
  trainingParameters->addField(QStringLiteral("尺寸模式"), ui_->shapeMode);
  trainingParameters->addField(QStringLiteral("训练起始角度 / °"), ui_->buildStart);
  trainingParameters->addField(QStringLiteral("训练角度范围 / °"), ui_->buildExtent);
  trainingParameters->addField(QStringLiteral("训练最小比例"), ui_->buildScaleMin);
  trainingParameters->addField(QStringLiteral("训练最大比例"), ui_->buildScaleMax);
  training->addWidget(trainingParameters);
  auto changeBuild = [this] {
    if (session_->syncing) return;
    EditGuard edit(*this, QStringLiteral("修改模板"));
    if (auto* m = session_->currentModel()) {
      m->angleStart = ui_->buildStart->value();
      m->angleExtent = ui_->buildExtent->value();
      const bool scaled = ui_->shapeMode->currentIndex() == 1;
      if (scaled != m->scaled) {
        m->scaleMin = scaled ? .9 : 1.;
        m->scaleMax = scaled ? 1.1 : 1.;
      } else if (scaled && (sender() == ui_->buildScaleMin || sender() == ui_->buildScaleMax)) {
        const bool changedMinimum = sender() == ui_->buildScaleMin;
        if (changedMinimum)
          m->scaleMin = ui_->buildScaleMin->value();
        else
          m->scaleMax = ui_->buildScaleMax->value();
      }
      m->scaled = scaled;
      m->artifact.clear();
      m->artifactKey.clear();
      m->outline = {};
      rangeChanged(true);
    }
  };
  connect(ui_->buildStart, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, changeBuild);
  connect(ui_->buildExtent, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
          changeBuild);
  connect(ui_->shapeMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, changeBuild);
  connect(ui_->buildScaleMin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
          changeBuild);
  connect(ui_->buildScaleMax, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
          changeBuild);
  auto* rebuild = new QPushButton(QStringLiteral("重建模型"), ui_->templatePanel);
  rebuild->setObjectName("rebuildModel");
  training->addWidget(rebuild);
  connect(rebuild, &QPushButton::clicked, this, [this] {
    EditGuard edit(*this, QStringLiteral("修改模板"));
    if (auto* m = session_->currentModel()) {
      m->artifact.clear();
      m->artifactKey.clear();
      rangeChanged(true);
    }
  });
  ui_->modelStatus = new QLabel(ui_->templatePanel);
  ui_->modelStatus->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  training->addWidget(ui_->modelStatus);
  layout->addWidget(ui_->templatePanel);
  ui_->rangeEditPanel = new QWidget(parent);
  auto* editing = new QVBoxLayout(ui_->rangeEditPanel);
  editing->setContentsMargins(0, 0, 0, 0);
  editing->setAlignment(Qt::AlignTop);
  editing->setSizeConstraint(QLayout::SetMinimumSize);
  ui_->roiPurpose = new QComboBox(ui_->rangeEditPanel);
  ui_->roiPurpose->setObjectName("roiPurpose");
  connect(ui_->roiPurpose, QOverload<int>::of(&QComboBox::activated), this, [this] {
    syncNodeSettings();
    updateRangeView();
  });
  auto* buttons = new QHBoxLayout;
  buttons->addWidget(ui_->roiPurpose, 1);
  ui_->editRange = new QPushButton(QStringLiteral("编辑范围"), ui_->rangeEditPanel);
  ui_->clearRange = new QPushButton(QStringLiteral("清除"), ui_->rangeEditPanel);
  buttons->addWidget(ui_->editRange);
  buttons->addWidget(ui_->clearRange);
  editing->addLayout(buttons);
  connect(ui_->editRange, &QPushButton::clicked, this, [this] {
    (activeImageView())->setTool(ImageView::Tool::Rectangle);
  });
  connect(ui_->clearRange, &QPushButton::clicked, this, [this] {
    applyDocumentRoi({});
  });
  ui_->addExclusion = new QPushButton(QStringLiteral("添加排除范围"), ui_->rangeEditPanel);
  ui_->addExclusion->setObjectName("addExclusion");
  ui_->removeExclusion = new QPushButton(QStringLiteral("移除当前排除范围"), ui_->rangeEditPanel);
  auto* exclusions = new QHBoxLayout;
  exclusions->addWidget(ui_->addExclusion);
  exclusions->addWidget(ui_->removeExclusion);
  editing->addLayout(exclusions);
  connect(ui_->addExclusion, &QPushButton::clicked, this, [this] {
    EditGuard edit(*this, QStringLiteral("修改排除范围"));
    auto* m = trainingView() ? session_->currentModel() : nullptr;
    if (trainingView() && !m) return;
    auto& list = m ? m->exclusions : session_->editableRange().exclusions;
    if (list.size() >= 16) return;
    list.append({});
    if (m) {
      m->artifact.clear();
      m->artifactKey.clear();
    }
    syncNodeSettings();
    ui_->roiPurpose->setCurrentIndex(list.size());
    rangeChanged(m != nullptr);
  });
  connect(ui_->removeExclusion, &QPushButton::clicked, this, [this] {
    int i = ui_->roiPurpose->currentIndex() - 1;
    if (i < 0) return;
    EditGuard edit(*this, QStringLiteral("修改排除范围"));
    auto* m = trainingView() ? session_->currentModel() : nullptr;
    auto& list = m ? m->exclusions : session_->editableRange().exclusions;
    if (i >= list.size()) return;
    list.remove(i);
    if (m) {
      m->artifact.clear();
      m->artifactKey.clear();
    }
    ui_->roiPurpose->setCurrentIndex(0);
    rangeChanged(m != nullptr);
  });
  ui_->roiInfo = new QLabel(ui_->rangeEditPanel);
  ui_->roiInfo->setObjectName("roiInfo");
  ui_->roiInfo->setWordWrap(true);
  editing->addWidget(ui_->roiInfo);
  auto* geometry = new ParameterGrid(ui_->rangeEditPanel);
  ui_->roiAngle = new ParameterDoubleSpinBox(geometry);
  ui_->roiAngle->setObjectName("roiAngleDegrees");
  ui_->roiAngle->setRange(-180, 180);
  ui_->roiAngle->setDecimals(2);
  ui_->roiAngle->setKeyboardTracking(false);
  geometry->addField(QStringLiteral("ROI 角度 / °"), ui_->roiAngle);
  ui_->roiInner = new ParameterDoubleSpinBox(geometry);
  ui_->roiInner->setObjectName("roiInnerRadius");
  ui_->roiInner->setRange(.01, 1e6);
  ui_->roiInner->setDecimals(2);
  ui_->roiInner->setKeyboardTracking(false);
  geometry->addField(QStringLiteral("环形内半径 / px"), ui_->roiInner);
  editing->addWidget(geometry);
  for (auto* field : {ui_->roiAngle, ui_->roiInner})
    connect(field, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [this, field](double value) {
              if (session_->syncing || ui_->runQueue.active() ||
                  !activeImageView()->roiEditingEnabled())
                return;
              auto roi = currentNodeRoi();
              if (field == ui_->roiAngle)
                roi.angle = value;
              else
                roi.innerRatio = std::clamp(value / (roi.bounds.width() / 2), .01, .99);
              applyDocumentRoi(roi);
            });
  layout->addWidget(ui_->rangeEditPanel);
  for (auto* button : parent->findChildren<QPushButton*>())
    button->setMinimumHeight(30);
  for (auto* field : parent->findChildren<QComboBox*>())
    field->setMinimumHeight(30);
  for (auto* field : ui_->templatePanel->findChildren<QDoubleSpinBox*>())
    field->setMinimumHeight(30);
}

Roi MainWindow::currentNodeRoi() const {
  const int role = ui_->roiPurpose ? ui_->roiPurpose->currentIndex() : 0;
  if (trainingView()) {
    const auto* m = session_->currentModel();
    if (!m) return {};
    return role > 0 ? m->exclusions.value(role - 1) : m->trainingRoi;
  }
  const auto s = session_->effectiveRange();
  return role > 0 ? s.exclusions.value(role - 1) : s.scope == ScopeMode::Manual ? s.roi : Roi{};
}

void MainWindow::applyDocumentRoi(const Roi& roi) {
  EditGuard edit(*this, QStringLiteral("修改 ROI"));
  if (ui_->runQueue.active() || viewPinnedElsewhere() ||
      (session_->nodeContext() && session_->selectedStep < 0))
    return;
  const int role = ui_->roiPurpose->currentIndex();
  if (trainingView()) {
    auto* m = session_->currentModel();
    if (!m) return;
    if (role > 0 && role <= m->exclusions.size())
      m->exclusions[role - 1] = roi;
    else if (role == 0)
      m->trainingRoi = roi;
    m->artifact.clear();
    m->artifactKey.clear();
    rangeChanged(true);
  } else {
    auto& s = session_->editableRange();
    if (role > 0 && role <= s.exclusions.size())
      s.exclusions[role - 1] = roi;
    else if (role == 0) {
      s.roi = roi;
      s.scope = roi.kind == RoiKind::None ? ScopeMode::Full : ScopeMode::Manual;
      s.regionSource = -1;
    }
    s.referenceSize = session_->document.preview.size();
    rangeChanged();
  }
}

void MainWindow::changeNodeScope(int row) {
  if (session_->syncing || ui_->runQueue.active()) return;
  EditGuard edit(*this, QStringLiteral("修改作用范围"));
  auto& s = session_->editableRange();
  const int value = ui_->nodeScope->itemData(row).toInt();
  s.scope = static_cast<ScopeMode>(value);
  if (s.scope != ScopeMode::Region) s.regionSource = -1;
  if (s.scope == ScopeMode::Manual) s.referenceSize = session_->document.preview.size();
  rangeChanged();
}

void MainWindow::syncNodeSettings() {
  if (!ui_->roiPurpose) return;
  session_->document.sharedNodeSettings = session_->sharedRanges;
  session_->document.models = session_->models;
  {
    const QScopedValueRollback<bool> guard(session_->syncing, true);
    const bool valid =
        session_->document.hasImage() &&
        (!session_->nodeContext() ||
         session_->selectedStep >= 0 && session_->selectedStep < session_->workflow.size());
    const bool geometry =
        valid &&
        (sourceTool(session_->document.parameters.algorithm) ||
         dataTool(session_->document.parameters.algorithm) ||
         session_->document.parameters.algorithm == Algorithm::StereoRectify ||
         session_->document.parameters.algorithm == Algorithm::StructuredDecode) &&
        session_->document.parameters.algorithm != Algorithm::CloudSelect &&
        session_->nodeContext();
    const bool match = valid && matching(session_->document.parameters.algorithm);
    const bool train = match && trainingView();
    ui_->matchingTabs->setVisible(match);
    ui_->modelChoice->setVisible(match);
    ui_->rangePanel->setVisible(valid && !train && !geometry);
    ui_->templatePanel->setVisible(train);
    ui_->templateFileActions->setVisible(valid && match);
    ui_->loadTemplate->setEnabled(!ui_->runQueue.active());
    ui_->rangeEditPanel->setVisible(valid && !geometry);
    ui_->rangeOverride->setVisible(valid && !train && !geometry);
    ui_->restoreRange->setVisible(valid && !train && !geometry);
    ui_->parameterPanel->setParameterPagesVisible(!train);
    QSignalBlocker a(ui_->nodeScope), b(ui_->regionInput), c(ui_->positionMode), d(ui_->poseInput),
        e(ui_->poseInstance), f(ui_->rangeOverride), g(ui_->modelChoice), h(ui_->buildStart),
        j(ui_->buildExtent), k(ui_->roiPurpose);
    if (!valid) {
      auto* view = activeImageView();
      view->setRoiEditingEnabled(false);
      if (!viewPinnedElsewhere()) {
        view->setRoi({});
        view->setRangeOverlay({});
      }
      return;
    }
    const auto s = session_->effectiveRange();
    ui_->modelChoice->clear();
    ui_->modelChoice->addItem(QStringLiteral("模型 · 未选择"), QString());
    for (const auto& m : session_->models)
      if (m.algorithm == session_->document.parameters.algorithm &&
          m.independent == !session_->nodeContext())
        ui_->modelChoice->addItem(QStringLiteral("模型 · ") + m.name, m.id);
    showSourceSelection(ui_->modelChoice, s.modelId, QString());
    const auto* model = session_->currentModel();
    const bool shape = match && session_->document.parameters.algorithm == Algorithm::ShapeMatch;
    const bool scaled = shape && model && model->scaled;
    ui_->trainingParameters->setFieldVisible(ui_->shapeMode, shape);
    ui_->trainingParameters->setFieldVisible(ui_->buildScaleMin, scaled);
    ui_->trainingParameters->setFieldVisible(ui_->buildScaleMax, scaled);
    ui_->shapeMode->setCurrentIndex(scaled ? 1 : 0);
    if (scaled) {
      constexpr double increment = .0001;
      ui_->buildScaleMin->setMaximum(std::max(increment, ui_->buildScaleMax->maximum()));
      ui_->buildScaleMax->setMinimum(increment);
      ui_->buildScaleMin->setValue(model->scaleMin);
      ui_->buildScaleMax->setValue(model->scaleMax);
      ui_->buildScaleMin->setMaximum(
          std::max(increment, model->scaleMax - (model->scaleMax == 1. ? increment : 0.)));
      ui_->buildScaleMax->setMinimum(model->scaleMin + (model->scaleMin == 1. ? increment : 0.));
    }
    const auto& options = session_->document.parameters.options;
    const bool limited = scaled && options.contains("scaleMin") && options.contains("scaleMax");
    ui_->parameterPanel->limitSearchScaleCheck()->setChecked(limited);
    ui_->parameterPanel->matchingGrid()->setFieldVisible(
        ui_->parameterPanel->limitSearchScaleCheck(), scaled);
    ui_->parameterPanel->matchingGrid()->setFieldVisible(ui_->parameterPanel->searchScaleMinBox(),
                                                         limited);
    ui_->parameterPanel->matchingGrid()->setFieldVisible(ui_->parameterPanel->searchScaleMaxBox(),
                                                         limited);
    if (scaled) {
      const double minimum = options["scaleMin"].toDouble(model->scaleMin);
      const double maximum = options["scaleMax"].toDouble(model->scaleMax);
      ui_->parameterPanel->searchScaleMinBox()->setMaximum(
          ui_->parameterPanel->searchScaleMaxBox()->maximum());
      ui_->parameterPanel->searchScaleMaxBox()->setMinimum(
          ui_->parameterPanel->searchScaleMinBox()->minimum());
      ui_->parameterPanel->searchScaleMinBox()->setValue(minimum);
      ui_->parameterPanel->searchScaleMaxBox()->setValue(maximum);
      ui_->parameterPanel->searchScaleMinBox()->setMaximum(
          ui_->parameterPanel->searchScaleMaxBox()->value());
      ui_->parameterPanel->searchScaleMaxBox()->setMinimum(
          ui_->parameterPanel->searchScaleMinBox()->value());
    }
    ui_->saveTemplate->setEnabled(model && !model->artifact.isEmpty() &&
                                  model->artifactKey == modelBuildKey(*model) &&
                                  !ui_->runQueue.active());
    {
      QSignalBlocker refBlock(ui_->referenceChoice);
      const int referenceSelection = ui_->referenceChoice->currentData().toInt();
      ui_->referenceChoice->clear();
      for (int i = 0; i < session_->images.size(); ++i)
        ui_->referenceChoice->addItem(QFileInfo(session_->images[i].document.imagePath).fileName(),
                                      i);
      ui_->referenceChoice->setCurrentIndex(referenceSelection >= 0 &&
                                                    referenceSelection < session_->images.size()
                                                ? referenceSelection
                                                : session_->activeImage);
    }
    ui_->referenceInfo->setText(
        model && model->referenceImage.CountObj()
            ? QStringLiteral("参考图像 · %1\n%2 × %3 · 固定工程资源")
                  .arg(QFileInfo(model->referencePath).fileName())
                  .arg(model->preview.width())
                  .arg(model->preview.height())
        : model && model->artifactOnly
            ? QStringLiteral("已加载 SDK 模型 · 可直接查找\n重新训练需先设置参考图像")
            : QStringLiteral("请设置固定的模板参考图像"));
    ui_->referenceInfo->setToolTip(ui_->referenceInfo->text());
    if (model) {
      ui_->buildStart->setValue(model->angleStart);
      ui_->buildExtent->setValue(model->angleExtent);
      ui_->modelStatus->setText(
          model->artifactOnly         ? QStringLiteral("文件模板已就绪 · 无需重新训练")
          : model->artifact.isEmpty() ? QStringLiteral("模型待训练\n绘制训练范围后自动更新")
                                      : QStringLiteral("已训练 · %1 ms\n原点 Row · %2\n原点 Col · "
                                                       "%3\n查找直接复用模型")
                                            .arg(model->buildMs, 0, 'f', 2)
                                            .arg(model->origin.y(), 0, 'f', 2)
                                            .arg(model->origin.x(), 0, 'f', 2));
    } else
      ui_->modelStatus->setText(QStringLiteral("未设置模型"));
    const bool trainable = !ui_->runQueue.active() && model && !model->artifactOnly;
    ui_->buildStart->setEnabled(trainable);
    ui_->buildExtent->setEnabled(trainable);
    ui_->shapeMode->setEnabled(trainable);
    ui_->buildScaleMin->setEnabled(trainable);
    ui_->buildScaleMax->setEnabled(trainable);
    ui_->templatePanel->findChild<QPushButton*>("rebuildModel")->setEnabled(trainable);
    if (train && model && model->artifactOnly) ui_->rangeEditPanel->hide();
    const bool override = session_->nodeContext()
                              ? session_->document.rangeOverrides.value(session_->selectedStep)
                              : session_->document.workbenchOverrides.value(
                                    int(session_->document.parameters.algorithm));
    ui_->rangeOverride->setChecked(override);
    ui_->restoreRange->setEnabled(override && !ui_->runQueue.active());
    ui_->restoreRange->setVisible(override && !train);
    ui_->nodeScope->clear();
    ui_->nodeScope->addItem(QStringLiteral("输入有效范围"), int(ScopeMode::Full));
    ui_->nodeScope->addItem(QStringLiteral("手绘范围"), int(ScopeMode::Manual));
    if (session_->nodeContext())
      ui_->nodeScope->addItem(QStringLiteral("引用区域"), int(ScopeMode::Region));
    ui_->nodeScope->setCurrentIndex(ui_->nodeScope->findData(int(s.scope)));
    ui_->regionInput->clear();
    ui_->poseInput->clear();
    ui_->regionInput->addItem(QStringLiteral("请选择已连通区域"), -2);
    ui_->poseInput->addItem(QStringLiteral("请选择已连通定位"), -2);
    const WorkflowGraphView graph(session_->workflow, session_->workflowInputs,
                                  session_->workflowLinks);
    const auto names = session_->nodeNames();
    if (session_->nodeContext()) {
      for (int source : workflowObjectSources(graph, session_->selectedStep, "Region"))
        ui_->regionInput->addItem(names[source] + QStringLiteral(" → 区域"), source);
      for (int source : workflowObjectSources(graph, session_->selectedStep, "Match"))
        ui_->poseInput->addItem(names[source] + QStringLiteral(" → 位姿"), source);
    }
    showSourceSelection(ui_->regionInput, s.regionSource, -2);
    if (session_->nodeContext() && session_->selectedStep >= 0)
      fillNamedInput(ui_->regionInput, session_->selectedStep, "Region");
    ui_->regionInput->setVisible(s.scope == ScopeMode::Region && !train);
    if (auto* label =
            qobject_cast<QFormLayout*>(ui_->rangePanel->layout())->labelForField(ui_->regionInput))
      label->setVisible(ui_->regionInput->isVisible());
    ui_->positionMode->setCurrentIndex(s.poseSource == -1 ? 0 : 1);
    ui_->positionMode->setEnabled(session_->nodeContext() && !ui_->runQueue.active());
    ui_->positionMode->setVisible(session_->nodeContext() && !train);
    if (auto* label =
            qobject_cast<QFormLayout*>(ui_->rangePanel->layout())->labelForField(ui_->positionMode))
      label->setVisible(session_->nodeContext() && !train);
    showSourceSelection(ui_->poseInput, s.poseSource, -2);
    if (session_->nodeContext() && session_->selectedStep >= 0)
      fillNamedInput(ui_->poseInput, session_->selectedStep, "Match");
    const QSignalBlocker iterationBlock(ui_->poseIteration);
    ui_->poseIteration->setCurrentIndex(s.iteratePose ? 1 : 0);
    ui_->poseInstance->setValue(s.poseInstance + 1);
    for (QWidget* field :
         QVector<QWidget*>{static_cast<QWidget*>(ui_->poseInput), ui_->poseInstance,
                           ui_->poseIteration, ui_->referencePose}) {
      field->setVisible(s.poseSource != -1 && !train);
      if (auto* label = qobject_cast<QFormLayout*>(ui_->rangePanel->layout())->labelForField(field))
        label->setVisible(field->isVisible());
    }
    ui_->poseInstance->setToolTip(
        s.iteratePose ? QStringLiteral("建立 ROI 定位参考时使用的目标；执行时处理全部匹配目标")
                      : QStringLiteral("当前指定定位实例"));
    if (auto* label = qobject_cast<QLabel*>(qobject_cast<QFormLayout*>(ui_->rangePanel->layout())
                                                ->labelForField(ui_->poseInstance)))
      label->setText(s.iteratePose ? QStringLiteral("参考目标") : QStringLiteral("定位实例"));
    ui_->poseInstance->setVisible(s.poseSource != -1 && !train);
    if (auto* label =
            qobject_cast<QFormLayout*>(ui_->rangePanel->layout())->labelForField(ui_->poseInstance))
      label->setVisible(ui_->poseInstance->isVisible());
    int role = ui_->roiPurpose->currentIndex();
    ui_->roiPurpose->clear();
    ui_->roiPurpose->addItem(train   ? QStringLiteral("训练范围")
                             : match ? QStringLiteral("搜索范围")
                                     : QStringLiteral("处理范围"));
    const auto exclusions = train && model ? model->exclusions : s.exclusions;
    for (int i = 0; i < exclusions.size(); ++i)
      ui_->roiPurpose->addItem(QStringLiteral("排除范围 %1").arg(i + 1));
    ui_->roiPurpose->setCurrentIndex(std::max(0, std::min(role, ui_->roiPurpose->count() - 1)));
    ui_->roiPurpose->setVisible(ui_->roiPurpose->count() > 1);
    bool editable = !geometry && !ui_->runQueue.active() &&
                    (train ? model != nullptr
                           : ui_->roiPurpose->currentIndex() > 0 || s.scope != ScopeMode::Region);
    if (!train && s.poseSource != -1 && s.poseReferenceSet && session_->activeImage >= 0 &&
        (s.referencePixelKey.isEmpty() || s.referencePixelKey != session_->document.pixelKey)) {
      const auto& outputs = session_->images[session_->activeImage].workflowResult.nodeOutputs;
      if (s.poseSource >= 0 && s.poseSource < outputs.size() &&
          s.poseInstance < outputs[s.poseSource].objects.size()) {
        const auto& pose = outputs[s.poseSource].objects[s.poseInstance];
        editable = editable && QLineF(pose.center, s.referencePosition).length() < .5 &&
                   std::abs(pose.angle - s.referenceAngle) < .1 &&
                   std::abs(pose.values.value("scale", 1.) / s.referenceScale - 1.) < .001;
      } else
        editable = false;
    }
    bool freshPose = false;
    if (session_->nodeContext() && session_->activeImage >= 0) {
      const auto& image = session_->images[session_->activeImage];
      freshPose = image.workflowResultVersion == image.version && s.poseSource >= 0 &&
                  s.poseSource < image.workflowResult.nodeOutputs.size() &&
                  image.workflowResult.nodeOutputs[s.poseSource].state == NodeState::Success &&
                  s.poseInstance < image.workflowResult.nodeOutputs[s.poseSource].objects.size();
    }
    ui_->referencePose->setEnabled(freshPose && !ui_->runQueue.active());
    auto* view = activeImageView();
    if (!viewPinnedElsewhere())
      view->setRoi(!editable && !train && s.poseSource != -1 ? Roi{} : currentNodeRoi());
    editable = editable && !viewPinnedElsewhere();
    view->setRoiEditingEnabled(editable);
    ui_->editRange->setEnabled(editable);
    ui_->clearRange->setEnabled(editable);
    ui_->addExclusion->setEnabled(!ui_->runQueue.active() && (!train || model) &&
                                  exclusions.size() < 16);
    ui_->removeExclusion->setEnabled(editable && ui_->roiPurpose->currentIndex() > 0);
    ui_->removeExclusion->setVisible(ui_->roiPurpose->currentIndex() > 0);
    for (QWidget* field :
         QVector<QWidget*>{static_cast<QWidget*>(ui_->rangePanel), ui_->templatePanel,
                           ui_->modelChoice, ui_->rangeOverride, ui_->roiPurpose})
      field->setEnabled(!ui_->runQueue.active());
    QString detail = currentNodeRoi().kind == RoiKind::None ? QStringLiteral("未绘制")
                                                            : roiText(currentNodeRoi());
    if (!train && ui_->roiPurpose->currentIndex() == 0) {
      if (s.scope == ScopeMode::Full)
        detail = QStringLiteral("输入有效范围");
      else if (s.scope == ScopeMode::Region)
        detail = QStringLiteral("引用区域 · 只读");
    }
    if (ui_->roiAngle) {
      const auto roi = currentNodeRoi();
      const QSignalBlocker aa(ui_->roiAngle), bb(ui_->roiInner);
      ui_->roiAngle->parentWidget()->setVisible(roi.kind == RoiKind::RotatedRectangle);
      ui_->roiInner->parentWidget()->setVisible(roi.kind == RoiKind::Annulus);
      ui_->roiAngle->setValue(roi.angle);
      ui_->roiInner->setValue(roi.bounds.width() / 2 * roi.innerRatio);
      ui_->roiAngle->setEnabled(editable);
      ui_->roiInner->setEnabled(editable);
    }
    ui_->roiInfo->setText(
        (override && !train ? QStringLiteral("此图覆盖 · ") : QString()) +
        ui_->roiPurpose->currentText() + QStringLiteral(" · ") + detail +
        (viewPinnedElsewhere()
             ? QStringLiteral("\n视图已固定其他节点；解除固定或选回该节点后编辑 ROI")
         : !editable ? QStringLiteral("\n请在参考位置编辑；引用区域不可编辑")
                     : QString()));
    if (auto* label = qobject_cast<QLabel*>(
            qobject_cast<QFormLayout*>(ui_->rangePanel->layout())->labelForField(ui_->nodeInput)))
      label->setText(session_->document.parameters.algorithm == Algorithm::CloudSelect
                         ? QStringLiteral("像素参考")
                         : QStringLiteral("图像"));
    if (session_->document.parameters.algorithm == Algorithm::CloudSelect) {
      QSignalBlocker block(ui_->nodeInput);
      ui_->nodeInput->clear();
      ui_->nodeInput->addItem(session_->document.structuredFrames.isEmpty()
                                  ? QStringLiteral("由 A 输入提供 · 校正左图像素")
                                  : QStringLiteral("由 A 输入提供 · 结构光相机像素"),
                              -1);
      ui_->nodeInput->setEnabled(false);
      ui_->positionMode->setEnabled(false);
      int region = ui_->nodeScope->findData(int(ScopeMode::Region));
      if (region >= 0) ui_->nodeScope->removeItem(region);
    }
    static_cast<RangeForm*>(ui_->rangePanel->layout())->refreshRows();
  }
  refreshRangeContext();
}

void MainWindow::updateRangeView() {
  if (viewPinnedElsewhere()) {
    refreshNodeOutput();
    return;
  }
  auto* view = activeImageView();
  if (trainingView()) {
    const auto* m = session_->currentModel();
    const QImage image = m ? m->preview : QImage{};
    const bool preserve = view->property("trainingModel").toString() == (m ? m->id : QString());
    view->setProperty("trainingModel", m ? m->id : QString());
    view->setImage(image, preserve);
    view->setRangeOverlay({});
    view->setResults({});
    view->setResultImage({});
    view->setRoi(currentNodeRoi());
    if (m && m->trainingRoi.kind != RoiKind::None) {
      try {
        view->setRangeOverlay(imageDomainPath(m->referenceImage.ReduceDomain(trainingDomain(*m))));
      } catch (...) {}
    }
    view->setImageName(m ? QFileInfo(m->referencePath).fileName() + QStringLiteral(" · 参考")
                         : QString());
    if (session_->nodeContext()) {
      ui_->nodeInputImage = m ? m->referenceImage : mv::MvImage{};
      ui_->nodeProcessedImage = {};
      ui_->nodeInputDomain =
          m && m->referenceImage.CountObj() ? imageDomainPath(m->referenceImage) : QPainterPath{};
    }
  } else if (session_->nodeContext())
    refreshNodeOutput();
  else {
    view->setRangeOverlay({});
    view->setImage(session_->document.preview, true);
    view->setImageName(QFileInfo(session_->document.imagePath).fileName());
    view->setRoi(currentNodeRoi());
    view->setResults(session_->result.objects);
    view->setResultImage(session_->result.preview, imageDomainPath(session_->result.outputImage));
  }
  syncViewTools();
}
}  // namespace workbench
