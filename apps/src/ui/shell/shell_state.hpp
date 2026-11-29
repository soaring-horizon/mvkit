// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QMap>
#include <QPair>
#include <QVector>
#include <atomic>
#include <memory>

#include "model/spatial_data.hpp"
#include "runtime/execution.hpp"
#include "runtime/run_controller.hpp"
#include "ui/shell/studio_session.hpp"

class QAction;
class QCheckBox;
class QComboBox;
class QDockWidget;
class QDoubleSpinBox;
class QLabel;
class QMenu;
class QMenuBar;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QScrollArea;
class QSpinBox;
class QSplitter;
class QStackedWidget;
class QTabBar;
class QTabWidget;
class QTableWidget;
class QTemporaryDir;
class QTimer;
class QToolBar;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;
class QUndoStack;
class QWidget;

namespace workbench {

class BasicParameterPanel;
class ElidedLabel;
class FilmstripWidget;
class ImageView;
class MainWindow;
class ModelView;
class ParameterGrid;
class WorkflowView;

struct CachedDepthRange {
  std::weak_ptr<const SpatialData> data;
  ScalarRange range;
};

class EditGuard {
 public:
  EditGuard(MainWindow& owner, const QString& text, const QString& merge = {});
  ~EditGuard();
  EditGuard(const EditGuard&) = delete;
  EditGuard& operator=(const EditGuard&) = delete;

 private:
  MainWindow& owner_;
  std::shared_ptr<EditState> before_;
  QString text_, merge_;
};

// Internal UI widget references and transient runtime controllers owned by MainWindow.
struct ShellUi {
  ShellUi(QObject* owner, const QString& workerProgram) : execution(owner, workerProgram) {}

  // Execution & async resource loading
  ExecutionService execution;
  RunController runQueue;
  std::shared_ptr<QTemporaryDir> batchCalibrationDirectory;
  quint64 pendingQueueGeneration = 0;
  QJsonObject pendingProvenance;
  QTimer* autoPreview = nullptr;
  bool batchSwitch = false;
  QString lastSingleImage, pendingOperator;
  QString pendingImage;
  quint64 pendingVersion = 0;
  bool pendingWorkflow = false;
  bool loading = false;
  bool closeAfterLoading = false;
  std::shared_ptr<std::atomic_bool> loadingCancel;

  // Undo/redo history
  QUndoStack* editHistory = nullptr;
  QAction *undoAction = nullptr, *redoAction = nullptr;
  int editDepth = 0;
  quint64 editNavigation = 0;
  bool restoringEdit = false;
  std::unique_ptr<EditGuard> nodeMoveEdit;

  // Extracted sub-panels
  FilmstripWidget* filmstrip = nullptr;
  BasicParameterPanel* parameterPanel = nullptr;
  QScrollArea* operatorScroll = nullptr;

  // Spatial & depth-scale UI
  std::shared_ptr<const SpatialData> spatialView;
  QComboBox *spatialChoice = nullptr, *spatialWorkbenchChoice = nullptr;
  QComboBox *spatialColor = nullptr, *spatialWorkbenchColor = nullptr;
  QWidget *spatialHeader = nullptr, *spatialWorkbenchHeader = nullptr;
  ElidedLabel *spatialLegend = nullptr, *spatialWorkbenchLegend = nullptr;
  QMap<QString, SpatialPreview> spatialPreviews;
  int depthScaleMode = 0;
  ScalarRange manualDepthScale{0, 2, true};  // m; UI uses mm.
  QToolButton *depthScaleButton = nullptr, *workbenchDepthScaleButton = nullptr;
  QMap<quintptr, CachedDepthRange> depthRanges;
  QSplitter* spatialViews = nullptr;
  double residualTolerance = .1;
  bool residualOnlyOutside = false;

  // Range, template & geometry input controls
  QWidget* geometryInputPanel = nullptr;
  QLabel *calibrationResourceLabel = nullptr, *calibrationBoardLabel = nullptr;
  QComboBox *geometryA = nullptr, *geometryB = nullptr;
  QVector<QPair<QWidget*, QString>> geometryFields;
  QComboBox* poseIteration = nullptr;
  QDoubleSpinBox *roiAngle = nullptr, *roiInner = nullptr;
  QComboBox *nodeScope = nullptr, *roiPurpose = nullptr;
  QTabBar* matchingTabs = nullptr;
  QWidget *rangePanel = nullptr, *templatePanel = nullptr, *rangeEditPanel = nullptr;
  QComboBox *regionInput = nullptr, *poseInput = nullptr, *positionMode = nullptr,
            *modelChoice = nullptr, *referenceChoice = nullptr;
  QCheckBox* rangeOverride = nullptr;
  QPushButton *restoreRange = nullptr, *editRange = nullptr, *clearRange = nullptr,
              *addExclusion = nullptr, *removeExclusion = nullptr, *referencePose = nullptr;
  QSpinBox* poseInstance = nullptr;
  ParameterGrid* trainingParameters = nullptr;
  QDoubleSpinBox *buildStart = nullptr, *buildExtent = nullptr;
  QComboBox* shapeMode = nullptr;
  QDoubleSpinBox *buildScaleMin = nullptr, *buildScaleMax = nullptr;
  QLabel *referenceInfo = nullptr, *modelStatus = nullptr;
  QWidget* templateFileActions = nullptr;
  QPushButton *loadTemplate = nullptr, *saveTemplate = nullptr;

  // Chrome, docks, views, result tables & status bar
  WorkflowView* workflowView = nullptr;
  QStackedWidget* centerPages = nullptr;
  QWidget* imagePane = nullptr;
  QSplitter* views = nullptr;
  ModelView *modelView = nullptr, *nodeModelView = nullptr;
  QAction *view2d = nullptr, *view3d = nullptr;
  QTreeWidget *library = nullptr, *nodeLibrary = nullptr;
  QSplitter* librarySplit = nullptr;
  QWidget* nodeLibraryPanel = nullptr;
  QLabel* operatorsTitle = nullptr;
  QTreeWidgetItem* recentGroup = nullptr;

  ImageView *view = nullptr, *nodeView = nullptr;
  QDockWidget *nodeOutputDock = nullptr, *outputDock = nullptr;
  QTabWidget *outputTabs = nullptr, *nodeViewTabs = nullptr;
  QWidget *nodeOutputPanel = nullptr, *canvasHeader = nullptr;
  QLabel *nodeOutputType = nullptr, *resultState = nullptr;
  QTabBar* centerTab = nullptr;
  QComboBox *nodeInput = nullptr, *nodeSearch = nullptr, *workflowOutputChoice = nullptr;
  QToolButton *pinView = nullptr, *floatView = nullptr, *compareSource = nullptr;
  QString pinnedViewNode;
  bool compareNodeInput = true;

  Result inspectedResult;
  mv::MvImage nodeInputImage, nodeProcessedImage;
  QPainterPath nodeInputDomain;
  QTableWidget *results = nullptr, *variables = nullptr;
  QComboBox* calibrationDetails = nullptr;
  QPlainTextEdit* logs = nullptr;

  QToolButton *workbenchMode = nullptr, *workflowModeButton = nullptr, *maximizeButton = nullptr;
  QMenuBar* mainMenu = nullptr;
  QToolBar* mainToolbar = nullptr;
  QLabel *projectCaption = nullptr, *imageTitle = nullptr, *imageInfo = nullptr, *roiInfo = nullptr,
         *objectInfo = nullptr;
  QLabel *operatorStatus = nullptr, *workbenchTiming = nullptr, *zoomStatus = nullptr,
         *taskStatus = nullptr, *summary = nullptr;
  QToolButton* locateIssue = nullptr;
  int issueNode = NodeIndex::None;
  QString issueField;
  QProgressBar* progress = nullptr;
  QString timingText;
  QString operatorStatusText = QStringLiteral("算子状态 · 就绪");

  QByteArray defaultLayout;
  QByteArray modeLayouts[2], modeViewSplits[2], modeSpatialSplits[2];
  bool modeLayoutReady = false;

  QAction *runAction = nullptr, *saveAction = nullptr, *saveAsAction = nullptr,
          *clearRoiAction = nullptr, *singleRunAction = nullptr, *currentRunAction = nullptr,
          *autoPreviewAction = nullptr;
  QMenu* recentProjectsMenu = nullptr;
  QAction *selectAction = nullptr, *panAction = nullptr, *rectangleAction = nullptr,
          *circleAction = nullptr, *overlayAction = nullptr, *cancelAction = nullptr;
};

}  // namespace workbench
