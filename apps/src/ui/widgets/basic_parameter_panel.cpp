// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/widgets/basic_parameter_panel.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QStyle>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

#include "model/workflow_ports.hpp"
#include "operators/operator_registry.hpp"
#include "ui/widgets/parameter_grid.hpp"
#include "ui/widgets/parameter_spin_box.hpp"

namespace workbench {
namespace {

QLabel* makeWrappingLabel(QWidget* parent) {
  auto* l = new QLabel(parent);
  l->setWordWrap(true);
  l->setTextInteractionFlags(Qt::TextSelectableByMouse);
  return l;
}

QString operatorSummaryText(Algorithm tool) {
  switch (tool) {
    case Algorithm::Regions:
      return QStringLiteral("灰度分割、可选形态学开运算及最小面积过滤，输出连通区域。");
    case Algorithm::Edges:
      return QStringLiteral("Canny 亚像素边缘提取，输出有序轮廓（XLD）。");
    case Algorithm::Filter:
      return QStringLiteral("方形奇数窗口的空间平滑滤波，输出同尺寸图像。");
    case Algorithm::Gray:
      return QStringLiteral("彩色转单通道灰度，或对输入强度做线性反相。");
    case Algorithm::ShapeMatch:
      return QStringLiteral("按模板边缘几何查找旋转目标，输出位置、角度与得分。");
    case Algorithm::NccMatch:
      return QStringLiteral("按归一化互相关查找灰度模板，输出位置、角度与相关性得分。");
    default:
      return operatorDefinition(tool).description;
  }
}

}  // namespace

BasicParameterPanel::BasicParameterPanel(
    const std::function<void(QVBoxLayout*, QWidget*)>& buildRangeSection,
    const std::function<void(BasicParameterPanel&)>& buildOptionSection, QWidget* parent)
    : QWidget(parent) {
  setMinimumWidth(270);
  setAutoFillBackground(true);

  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(13, 12, 13, 12);
  layout->setSpacing(10);
  layout->setSizeConstraint(QLayout::SetMinAndMaxSize);

  auto* title = new QHBoxLayout;
  operatorTitle_ = new QLabel(QStringLiteral("区域分割"), this);
  operatorTitle_->setObjectName("sectionTitle");
  operatorTitle_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
  title->addWidget(operatorTitle_, 1);
  layout->addLayout(title);

  auto* rangeHeading = new QToolButton(this);
  rangeHeading->setText(QStringLiteral("输入与范围 / 资源"));
  rangeHeading->setObjectName("rangeDetailsToggle");
  rangeHeading->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
  rangeHeading->setCheckable(true);
  rangeHeading->setChecked(true);
  rangeHeading->setArrowType(Qt::DownArrow);
  layout->addWidget(rangeHeading);

  rangeDetails_ = new QWidget(this);
  rangeDetails_->setObjectName("rangeDetails");
  auto* rangeLayout = new QVBoxLayout(rangeDetails_);
  rangeLayout->setContentsMargins(0, 0, 0, 0);
  rangeLayout->setSpacing(8);
  if (buildRangeSection) buildRangeSection(rangeLayout, rangeDetails_);
  layout->addWidget(rangeDetails_);

  connect(rangeHeading, &QToolButton::toggled, this, [this, rangeHeading](bool open) {
    rangeHeading->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
    rangeDetails_->setVisible(open);
  });

  parameterInput_ = makeWrappingLabel(this);
  parameterInput_->hide();
  operatorDescription_ = makeWrappingLabel(this);
  operatorDescription_->setObjectName("secondaryText");
  operatorDescription_->hide();
  layout->insertWidget(1, operatorDescription_);

  algorithm_ = new QComboBox(this);
  algorithm_->setObjectName("algorithmSelector");
  for (const auto& op : operatorRegistry()) {
    algorithm_->addItem(op.name, int(op.id));
  }
  algorithm_->hide();
  layout->addWidget(algorithm_);

  parameterPages_ = new QWidget(this);
  parameterLayout_ = new QVBoxLayout(parameterPages_);
  parameterLayout_->setContentsMargins(0, 0, 0, 0);
  parameterLayout_->setSpacing(8);

  auto* core = new QHBoxLayout;
  auto* coreHeading = new QLabel(QStringLiteral("基础参数"), parameterPages_);
  coreHeading->setProperty("coreHeading", true);
  coreHeading->setObjectName("parameterGroupHeading");
  core->addWidget(coreHeading, 1);

  resetParameters_ = new QToolButton(parameterPages_);
  resetParameters_->setObjectName("resetOperatorParameters");
  resetParameters_->setText(QStringLiteral("恢复默认"));
  resetParameters_->setToolTip(QStringLiteral("只恢复当前算子的处理参数，不改变 ROI、模板或连线"));
  core->addWidget(resetParameters_);
  parameterLayout_->addLayout(core);
  connect(resetParameters_, &QToolButton::clicked, this, &BasicParameterPanel::resetRequested);

  auto notifyEdited = [this] {
    emit parameterEdited(sender());
  };

  auto real = [this, notifyEdited](const char* name, double lo, double hi, double value,
                                   int decimals, QWidget* host) {
    auto* box = new ParameterDoubleSpinBox(host);
    box->setObjectName(name);
    box->setRange(lo, hi);
    box->setDecimals(decimals);
    box->setValue(value);
    box->setKeyboardTracking(false);
    box->setButtonSymbols(QAbstractSpinBox::NoButtons);
    connect(box, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [notifyEdited](double) {
              notifyEdited();
            });
    return box;
  };
  auto integer = [this, notifyEdited](const char* name, int lo, int hi, int value, QWidget* host) {
    auto* box = new ParameterSpinBox(host);
    box->setObjectName(name);
    box->setRange(lo, hi);
    box->setValue(value);
    box->setKeyboardTracking(false);
    box->setButtonSymbols(QAbstractSpinBox::NoButtons);
    connect(box, QOverload<int>::of(&QSpinBox::valueChanged), this, [notifyEdited](int) {
      notifyEdited();
    });
    return box;
  };

  auto* regions = new ParameterGrid;
  thresholdMethod_ = new QComboBox(regions);
  thresholdMethod_->addItems({QStringLiteral("固定灰度范围"), QStringLiteral("全局自动阈值"),
                              QStringLiteral("局部动态阈值")});
  thresholdPolarity_ = new QComboBox(regions);
  thresholdPolarity_->addItems({QStringLiteral("亮目标"), QStringLiteral("暗目标")});
  for (auto* box : {thresholdMethod_, thresholdPolarity_}) {
    connect(box, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [notifyEdited](int) {
      notifyEdited();
    });
  }
  thresholdWindow_ = integer("localWindow", 3, 255, 31, regions);
  thresholdWindow_->setSingleStep(2);
  thresholdOffset_ = real("localOffset", 0, 65535, 8, 2, regions);
  regions->addField(QStringLiteral("阈值方法"), thresholdMethod_);
  regions->addField(QStringLiteral("前景极性"), thresholdPolarity_);
  regions->addField(QStringLiteral("局部均值窗口 / px"), thresholdWindow_);
  regions->addField(QStringLiteral("相对均值偏移"), thresholdOffset_);
  minimum_ = real("minimumGray", -2147483648., 2147483647., 105, 3, regions);
  maximum_ = real("maximumGray", -2147483648., 2147483647., 255, 3, regions);
  opening_ = real("openingRadius", 0, 100, 1.5, 2, regions);
  area_ = real("minimumArea", 0, 1e12, 150, 1, regions);
  regions->addField(QStringLiteral("灰度下限"), minimum_);
  regions->addField(QStringLiteral("灰度上限"), maximum_);
  regions->addField(QStringLiteral("开运算半径 / px"), opening_);
  regions->addField(QStringLiteral("最小面积 / px²"), area_);
  parameterForms_.append(regions);
  parameterLayout_->addWidget(regions);

  auto* edges = new ParameterGrid;
  sigma_ = real("cannyAlpha", .3, 10, 1.2, 2, edges);
  low_ = integer("cannyLow", 0, 65535, 18, edges);
  high_ = integer("cannyHigh", 0, 65535, 40, edges);
  edges->addField(QStringLiteral("平滑系数"), sigma_);
  edges->addField(QStringLiteral("低阈值"), low_);
  edges->addField(QStringLiteral("高阈值"), high_);
  parameterForms_.append(edges);
  parameterLayout_->addWidget(edges);

  auto* filtering = new ParameterGrid;
  filterType_ = new QComboBox(filtering);
  filterType_->setObjectName("filterMethod");
  filterType_->addItems(
      {QStringLiteral("均值滤波"), QStringLiteral("高斯滤波"), QStringLiteral("中值滤波")});
  mask_ = integer("filterSize", 3, 31, 7, filtering);
  mask_->setSingleStep(2);
  filtering->addField(QStringLiteral("滤波方法"), filterType_);
  filtering->addField(QStringLiteral("窗口尺寸 / px"), mask_);
  parameterForms_.append(filtering);
  parameterLayout_->addWidget(filtering);

  auto* gray = new ParameterGrid;
  grayType_ = new QComboBox(gray);
  grayType_->setObjectName("grayMethod");
  grayType_->addItems({QStringLiteral("转为灰度"), QStringLiteral("灰度反相")});
  gray->addField(QStringLiteral("处理方法"), grayType_);
  parameterForms_.append(gray);
  parameterLayout_->addWidget(gray);

  auto* matching = matchingParameters_ = new ParameterGrid;
  templatePath_ = new QLineEdit(matching);
  templatePath_->setObjectName("templatePath");
  templatePath_->setPlaceholderText(QStringLiteral("请在模板页设置参考图像"));
  auto* browse = new QPushButton(QStringLiteral("选择模板…"), matching);
  score_ = real("matchScore", 0, 1, .7, 3, matching);
  matches_ = integer("matchCount", 1, 100, 1, matching);
  angleStart_ = real("angleStart", -180, 180, -10, 1, matching);
  angleExtent_ = real("angleExtent", 0, 360, 20, 1, matching);
  limitSearchScale_ = new QCheckBox(QStringLiteral("限定查找比例"), matching);
  limitSearchScale_->setObjectName("limitSearchScale");
  limitSearchScale_->setToolTip(QStringLiteral("默认查找整个训练比例范围。限定后取两者交集。"));
  searchScaleMin_ = real("matchScaleMin", .0001, 1e6, .9, 4, matching);
  searchScaleMax_ = real("matchScaleMax", .0001, 1e6, 1.1, 4, matching);
  for (auto* box : {searchScaleMin_, searchScaleMax_})
    box->setSingleStep(.01);
  connect(limitSearchScale_, &QCheckBox::toggled, this, [notifyEdited](bool) {
    notifyEdited();
  });
  templatePath_->hide();
  browse->hide();
  matching->addField(QStringLiteral("最低得分"), score_);
  matching->addField(QStringLiteral("匹配数量"), matches_);
  matching->addField(QStringLiteral("起始角度 / °"), angleStart_);
  matching->addField(QStringLiteral("角度范围 / °"), angleExtent_);
  matching->addField(QStringLiteral("比例范围"), limitSearchScale_);
  matching->addField(QStringLiteral("查找最小比例"), searchScaleMin_);
  matching->addField(QStringLiteral("查找最大比例"), searchScaleMax_);
  matching->setFieldVisible(limitSearchScale_, false);
  matching->setFieldVisible(searchScaleMin_, false);
  matching->setFieldVisible(searchScaleMax_, false);
  parameterForms_.append(matching);
  parameterLayout_->addWidget(matching);

  connect(browse, &QPushButton::clicked, this, [this] {
    const auto path =
        QFileDialog::getOpenFileName(window(), QStringLiteral("模板图像"), {},
                                     QStringLiteral("图像 (*.png *.jpg *.bmp *.tif *.tiff)"));
    if (!path.isEmpty()) templatePath_->setText(path);
  });
  connect(templatePath_, &QLineEdit::textChanged, this, &BasicParameterPanel::referencePathEdited);
  connect(filterType_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
          [notifyEdited](int) {
            notifyEdited();
          });
  connect(grayType_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
          [notifyEdited](int) {
            notifyEdited();
          });

  if (buildOptionSection) buildOptionSection(*this);
  layout->addWidget(parameterPages_);

  auto* note = makeWrappingLabel(this);
  note->setObjectName("secondaryText");
  note->setText(QStringLiteral("F5 运行当前数据；Shift+F5 运行所选。自动预览可在执行菜单关闭。"));
  layout->addWidget(note);

  validation_ = makeWrappingLabel(this);
  validation_->setObjectName("validationMessage");
  layout->addWidget(validation_);

  auto* advanced = new QToolButton(this);
  advanced->setText(QStringLiteral("高级参数"));
  advanced->setObjectName("advancedParameters");
  advanced->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
  advanced->setArrowType(Qt::RightArrow);
  advanced->setCheckable(true);
  layout->addWidget(advanced);

  advancedPages_ = new QWidget(this);
  advancedPages_->setObjectName("advancedParameterPages");
  auto* advancedLayout = new QVBoxLayout(advancedPages_);
  advancedLayout->setContentsMargins(0, 0, 0, 0);
  for (auto* page : parameterAdvancedForms_) {
    advancedLayout->addWidget(page);
  }
  advancedPages_->hide();
  layout->addWidget(advancedPages_);

  advancedDetails_ = makeWrappingLabel(this);
  advancedDetails_->setObjectName("secondaryText");
  advancedDetails_->hide();
  layout->addWidget(advancedDetails_);

  connect(advanced, &QToolButton::toggled, this, [this, advanced](bool open) {
    advanced->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
    advancedDetails_->setVisible(open);
    advancedPages_->setVisible(open);
  });
  layout->addStretch();

  connect(algorithm_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
    if (index < 0) return;
    showParameterPage(algorithm_->itemData(index).toInt());
    operatorTitle_->setText(operatorRegistry()[index].name);
    operatorDescription_->setText(operatorSummaryText(operatorRegistry()[index].id));
    advancedDetails_->setText(
        QStringLiteral(
            "输出类型：%1\n图像和 ROI 使用原图坐标。参数改变使旧结果失效，自动更新当前图像。")
            .arg(operatorRegistry()[index].output));
    emit parameterEdited(algorithm_);
  });
  showParameterPage(0);
}

void BasicParameterPanel::appendOptionToolForms(QWidget* coreGrid, QWidget* inputForm,
                                                QWidget* advancedForm, QWidget* afterRangeWidget) {
  parameterInputForms_.append(inputForm);
  parameterAdvancedForms_.append(advancedForm);
  auto* inputsLayout = qobject_cast<QVBoxLayout*>(rangeDetails_->layout());
  inputsLayout->insertWidget(inputsLayout->indexOf(afterRangeWidget) + 1, inputForm);
  parameterForms_.append(coreGrid);
  parameterLayout_->addWidget(coreGrid);
}

void BasicParameterPanel::showParameterPage(int algorithmId) {
  const int position = algorithm_->findData(algorithmId);
  const int current =
      std::clamp(position >= 5 ? position - 1 : position, 0, parameterForms_.size() - 1);
  for (int i = 0; i < parameterForms_.size(); ++i) {
    parameterForms_[i]->setVisible(i == current);
  }
  for (int i = 0; i < parameterInputForms_.size(); ++i) {
    const bool selected = i == current - 5;
    auto* inputs = static_cast<ParameterGrid*>(parameterInputForms_[i]);
    auto* advanced = static_cast<ParameterGrid*>(parameterAdvancedForms_[i]);
    inputs->setVisible(selected && inputs->hasFields());
    advanced->setVisible(selected && advanced->hasFields());
  }
  const bool configurable = static_cast<ParameterGrid*>(parameterForms_[current])->hasFields();
  parameterPages_->findChild<QLabel*>("parameterGroupHeading")->setVisible(configurable);
  resetParameters_->setVisible(configurable);
}

void BasicParameterPanel::syncFromParameters(const Parameters& p) {
  algorithm_->setCurrentIndex(algorithm_->findData(static_cast<int>(p.algorithm)));
  showParameterPage(static_cast<int>(p.algorithm));
  operatorTitle_->setText(multiViewInput(p) ? QStringLiteral("多视输入")
                                            : operatorDefinition(p.algorithm).name);
  operatorDescription_->setText(operatorSummaryText(p.algorithm));
  advancedDetails_->setText(
      QStringLiteral("输出：%1\n图像和 ROI 使用原图坐标。参数改变后重新处理当前图像。")
          .arg(outputSummary(p)));
  thresholdMethod_->setCurrentIndex(p.options.value("thresholdMethod").toInt());
  thresholdPolarity_->setCurrentIndex(p.options.value("dark").toInt());
  thresholdWindow_->setValue(p.options.value("localWindow").toInt(31));
  thresholdOffset_->setValue(p.options.value("localOffset").toDouble(8));
  minimum_->setValue(p.minimum);
  maximum_->setValue(p.maximum);
  opening_->setValue(p.opening);
  area_->setValue(p.minimumArea);
  sigma_->setValue(p.sigma);
  low_->setValue(p.edgeLow);
  high_->setValue(p.edgeHigh);
  filterType_->setCurrentIndex(p.filter);
  mask_->setValue(p.mask);
  grayType_->setCurrentIndex(p.gray);
  templatePath_->setText(p.templatePath);
  score_->setValue(p.score);
  matches_->setValue(p.matches);
  angleStart_->setValue(p.angleStart);
  angleExtent_->setValue(p.angleExtent);
}

void BasicParameterPanel::writeToParameters(
    Parameters& p, bool scaleChanged, const QVector<QPair<QWidget*, QString>>& optionFields) const {
  if (optionTool(p.algorithm)) {
    for (const auto& field : optionFields) {
      if (field.first->property("tool").toInt() == int(p.algorithm)) {
        if (auto* box = qobject_cast<QDoubleSpinBox*>(field.first))
          p.options[field.second] = box->value();
        else if (auto* integerBox = qobject_cast<QSpinBox*>(field.first))
          p.options[field.second] = integerBox->value();
        else if (auto* line = qobject_cast<QLineEdit*>(field.first))
          p.options[field.second] = line->text().trimmed().left(128);
        else if (auto* choice = qobject_cast<QComboBox*>(field.first))
          p.options[field.second] = choice->currentData().isValid()
                                        ? QJsonValue::fromVariant(choice->currentData())
                                        : QJsonValue(choice->currentIndex());
      }
    }
  }
  p.algorithm = static_cast<Algorithm>(algorithm_->currentData().toInt());
  if (p.algorithm == Algorithm::Regions) {
    p.options["thresholdMethod"] = thresholdMethod_->currentIndex();
    p.options["dark"] = thresholdPolarity_->currentIndex();
    p.options["localWindow"] = thresholdWindow_->value();
    p.options["localOffset"] = thresholdOffset_->value();
  }
  p.minimum = minimum_->value();
  p.maximum = maximum_->value();
  p.opening = opening_->value();
  p.minimumArea = area_->value();
  p.sigma = sigma_->value();
  p.edgeLow = low_->value();
  p.edgeHigh = high_->value();
  p.filter = filterType_->currentIndex();
  p.mask = mask_->value();
  p.gray = grayType_->currentIndex();
  p.templatePath = templatePath_->text();
  p.score = score_->value();
  p.matches = matches_->value();
  p.angleStart = angleStart_->value();
  p.angleExtent = angleExtent_->value();
  if (scaleChanged) {
    if (limitSearchScale_->isChecked()) {
      p.options["scaleMin"] = searchScaleMin_->value();
      p.options["scaleMax"] = searchScaleMax_->value();
    } else {
      p.options.remove("scaleMin");
      p.options.remove("scaleMax");
    }
  }
}

void BasicParameterPanel::updateGuidance(const Parameters& p) {
  QString detail;
  switch (p.algorithm) {
    case Algorithm::Regions: {
      auto* grid = static_cast<ParameterGrid*>(parameterForms_.first());
      const int mode = p.options.value("thresholdMethod").toInt();
      grid->setFieldVisible(minimum_, mode == 0);
      grid->setFieldVisible(maximum_, mode == 0);
      grid->setFieldVisible(thresholdPolarity_, mode != 0);
      grid->setFieldVisible(thresholdWindow_, mode == 2);
      grid->setFieldVisible(thresholdOffset_, mode == 2);
      detail = QStringLiteral(
          "全局自动使用最大类间方差，局部动态比较邻域均值。固定灰度上下限包含端点，使用原始像素值；"
          "开运算半径为 0 时跳过形态学处理。面积单位为 px²。");
      break;
    }
    case Algorithm::Edges:
      detail =
          QStringLiteral("平滑系数控制降噪；低阈值不得大于高阈值。输出亚像素轮廓，长度单位为 px。");
      break;
    case Algorithm::Filter:
      detail = p.filter == 2
                   ? QStringLiteral("中值滤波：奇数窗口，内部半径为窗口尺寸的一半向下取整。")
               : p.filter == 1
                   ? QStringLiteral("高斯滤波：窗口尺寸为奇数，当前使用 SDK 的离散高斯窗口。")
                   : QStringLiteral("均值滤波：窗口宽高相同，使用 3–31 的奇数尺寸。");
      break;
    case Algorithm::Gray:
      detail = p.gray ? QStringLiteral("灰度反相保持输入通道及有效范围。")
                      : QStringLiteral("三通道图像转为单通道；单通道输入保持原始像素。");
      break;
    case Algorithm::Polar:
    case Algorithm::GrayStats:
    case Algorithm::PlaneFit:
    case Algorithm::SphereFit:
    case Algorithm::ImageMorph:
    case Algorithm::ImageAffine:
    case Algorithm::ImageGradient:
    case Algorithm::ImageEnhance:
    case Algorithm::CalibrationDetect:
    case Algorithm::MonoCalibration:
    case Algorithm::StereoCalibration:
    case Algorithm::StructuredCalibration:
    case Algorithm::ImageRectify:
    case Algorithm::PlaneMeasure:
    case Algorithm::StereoRectify:
    case Algorithm::StereoDisparity:
    case Algorithm::StereoReconstruct:
    case Algorithm::CloudSelect:
    case Algorithm::CloudMeasure:
    case Algorithm::StereoImage:
    case Algorithm::DisparityFilter:
    case Algorithm::StructuredDecode:
    case Algorithm::StructuredReconstruct:
    case Algorithm::StructuredImage:
      detail = operatorDefinition(p.algorithm).description;
      break;
    case Algorithm::RegionMorph:
    case Algorithm::RegionFilter:
    case Algorithm::RegionFeatures:
    case Algorithm::RegionBoolean:
      detail = QStringLiteral(
          "区域工具使用真实 Region 数据。数量模式对空集合返回零；面积、尺寸、圆度各有独立单位。"
          "工作流输入由连线限定。");
      break;
    case Algorithm::ScaleCalibration:
      detail = QStringLiteral(
          "仅适合等比例、同一平面和固定成像条件。用已知像素长度与实际毫米长度建立比例，不用于透视或"
          "畸变校正。"
          "只接受 px 长度。");
      break;
    case Algorithm::RectangleFit:
      detail = QStringLiteral(
          "选择包含四边的轮廓。长边和短边为全边长，单位 px。方向沿长边，以图像顺时针为正。拟合 RMS "
          "使用全部采样点，超限时可检查叠加和残差。");
      break;
    case Algorithm::EllipseFit:
    case Algorithm::ContourProcess:
    case Algorithm::ContourFilter:
    case Algorithm::LineFit:
    case Algorithm::CircleFit:
    case Algorithm::Measure:
    case Algorithm::Judge:
      detail = QStringLiteral(
          "类型化输入来自已连通上游。几何保持原图坐标，长度为 px，夹角为 °。残差为全部输入点的 "
          "RMS。"
          "独立拟合测试显式使用当前图像 Canny；测量/判定需工作流输入。NG "
          "表示检测超差，不是算法失败。");
      break;
    default:
      detail = QStringLiteral(
          "得分范围 0–1；数量为最多返回的匹配实例。查找角度以 ° "
          "为单位，训练范围与训练角度在模板页独立配置。");
      break;
  }
  advancedDetails_->setText(
      QStringLiteral(
          "输出类型：%1\n%2\n参数或 ROI 改变后重新处理；恢复默认仅修改当前算子的处理参数。")
          .arg(operatorDefinition(p.algorithm).output, detail));
  for (auto* field : QVector<QWidget*>{minimum_, maximum_, low_, high_, mask_}) {
    const bool invalid = field == minimum_ || field == maximum_
                             ? p.algorithm == Algorithm::Regions &&
                                   p.options.value("thresholdMethod").toInt() == 0 &&
                                   p.minimum > p.maximum
                         : field == low_ || field == high_
                             ? p.algorithm == Algorithm::Edges && p.edgeLow > p.edgeHigh
                             : p.algorithm == Algorithm::Filter && p.mask % 2 == 0;
    if (field->property("invalidParameter").toBool() != invalid) {
      field->setProperty("invalidParameter", invalid);
      field->style()->unpolish(field);
      field->style()->polish(field);
    }
  }
  minimum_->setToolTip(QStringLiteral("原始灰度下限，须不大于灰度上限"));
  maximum_->setToolTip(QStringLiteral("原始灰度上限，须不小于灰度下限"));
  mask_->setToolTip(QStringLiteral("窗口宽高相同；3–31 的奇数像素尺寸"));
}

void BasicParameterPanel::resetDefaults(
    Parameters& p, const QVector<QPair<QWidget*, QString>>& optionFields) const {
  Parameters defaults;
  switch (p.algorithm) {
    case Algorithm::Regions:
      p.minimum = defaults.minimum;
      p.maximum = defaults.maximum;
      p.options = {};
      p.opening = defaults.opening;
      p.minimumArea = defaults.minimumArea;
      break;
    case Algorithm::Edges:
      p.sigma = defaults.sigma;
      p.edgeLow = defaults.edgeLow;
      p.edgeHigh = defaults.edgeHigh;
      break;
    case Algorithm::Filter:
      p.filter = defaults.filter;
      p.mask = defaults.mask;
      break;
    case Algorithm::Gray:
      p.gray = defaults.gray;
      break;
    default:
      p.score = defaults.score;
      p.matches = defaults.matches;
      p.angleStart = defaults.angleStart;
      p.angleExtent = defaults.angleExtent;
      if (p.algorithm == Algorithm::ShapeMatch) {
        p.options.remove("scaleMin");
        p.options.remove("scaleMax");
      }
      break;
  }
  if (optionTool(p.algorithm)) {
    QJsonObject inputs;
    for (const auto& field : optionFields) {
      if (field.first->property("tool").toInt() == int(p.algorithm) &&
          field.first->property("inputParameter").toBool() && p.options.contains(field.second)) {
        inputs.insert(field.second, p.options[field.second]);
      }
    }
    p.options = inputs;
  }
}

bool BasicParameterPanel::isScaleControl(const QObject* source) const {
  return source == limitSearchScale_ || source == searchScaleMin_ || source == searchScaleMax_;
}

QWidget* BasicParameterPanel::primaryFieldForAlgorithm(Algorithm algorithm) const {
  if (algorithm == Algorithm::Filter) return mask_;
  if (algorithm == Algorithm::Edges) return low_;
  if (algorithm == Algorithm::Gray) return grayType_;
  if (algorithm == Algorithm::Regions) return minimum_;
  return score_;
}

void BasicParameterPanel::hideResetButton() {
  if (resetParameters_) resetParameters_->hide();
}

void BasicParameterPanel::setParameterPagesVisible(bool visible) {
  if (parameterPages_) parameterPages_->setVisible(visible);
}

}  // namespace workbench
