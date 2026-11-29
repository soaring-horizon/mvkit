// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QPair>
#include <QVector>
#include <QWidget>
#include <functional>

#include "model/document.hpp"

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QSpinBox;
class QToolButton;
class QVBoxLayout;

namespace workbench {

class ParameterGrid;

class BasicParameterPanel final : public QWidget {
  Q_OBJECT
 public:
  BasicParameterPanel(const std::function<void(QVBoxLayout*, QWidget*)>& buildRangeSection,
                      const std::function<void(BasicParameterPanel&)>& buildOptionSection,
                      QWidget* parent = nullptr);

  void appendOptionToolForms(QWidget* coreGrid, QWidget* inputForm, QWidget* advancedForm,
                             QWidget* afterRangeWidget);
  void showParameterPage(int algorithmId);
  void syncFromParameters(const Parameters& p);
  void writeToParameters(Parameters& p, bool scaleChanged,
                         const QVector<QPair<QWidget*, QString>>& optionFields) const;
  void updateGuidance(const Parameters& p);
  void resetDefaults(Parameters& p, const QVector<QPair<QWidget*, QString>>& optionFields) const;

  bool isScaleControl(const QObject* source) const;

  QComboBox* algorithmSelector() const { return algorithm_; }

  QLabel* operatorTitleLabel() const { return operatorTitle_; }

  QLabel* parameterInputLabel() const { return parameterInput_; }

  QLabel* validationLabel() const { return validation_; }

  ParameterGrid* matchingGrid() const { return matchingParameters_; }

  QCheckBox* limitSearchScaleCheck() const { return limitSearchScale_; }

  QDoubleSpinBox* searchScaleMinBox() const { return searchScaleMin_; }

  QDoubleSpinBox* searchScaleMaxBox() const { return searchScaleMax_; }

  QWidget* rangeDetailsWidget() const { return rangeDetails_; }

  QWidget* primaryFieldForAlgorithm(Algorithm algorithm) const;
  void hideResetButton();
  void setParameterPagesVisible(bool visible);

 signals:
  void parameterEdited(QObject* source);
  void resetRequested();
  void referencePathEdited(const QString& path);

 private:
  QWidget* rangeDetails_ = nullptr;
  QLabel* operatorTitle_ = nullptr;
  QLabel* operatorDescription_ = nullptr;
  QLabel* parameterInput_ = nullptr;
  QLabel* advancedDetails_ = nullptr;
  QLabel* validation_ = nullptr;
  QComboBox* algorithm_ = nullptr;
  QToolButton* resetParameters_ = nullptr;
  QWidget* parameterPages_ = nullptr;
  QVBoxLayout* parameterLayout_ = nullptr;
  QWidget* advancedPages_ = nullptr;
  QVector<QWidget*> parameterForms_;
  QVector<QWidget*> parameterInputForms_;
  QVector<QWidget*> parameterAdvancedForms_;

  QComboBox* thresholdMethod_ = nullptr;
  QComboBox* thresholdPolarity_ = nullptr;
  QSpinBox* thresholdWindow_ = nullptr;
  QDoubleSpinBox* thresholdOffset_ = nullptr;
  QDoubleSpinBox* minimum_ = nullptr;
  QDoubleSpinBox* maximum_ = nullptr;
  QDoubleSpinBox* opening_ = nullptr;
  QDoubleSpinBox* area_ = nullptr;
  QDoubleSpinBox* sigma_ = nullptr;
  QSpinBox* low_ = nullptr;
  QSpinBox* high_ = nullptr;
  QComboBox* filterType_ = nullptr;
  QSpinBox* mask_ = nullptr;
  QComboBox* grayType_ = nullptr;

  ParameterGrid* matchingParameters_ = nullptr;
  QLineEdit* templatePath_ = nullptr;
  QDoubleSpinBox* score_ = nullptr;
  QSpinBox* matches_ = nullptr;
  QDoubleSpinBox* angleStart_ = nullptr;
  QDoubleSpinBox* angleExtent_ = nullptr;
  QCheckBox* limitSearchScale_ = nullptr;
  QDoubleSpinBox* searchScaleMin_ = nullptr;
  QDoubleSpinBox* searchScaleMax_ = nullptr;
};

}  // namespace workbench
