// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QMainWindow>
#include <QStringList>
#include <atomic>
#include <functional>
#include <memory>

#include "io/delivery_report.hpp"
#include "runtime/execution.hpp"
#include "ui/views/image_view.hpp"

class QCloseEvent;
class QComboBox;
class QDockWidget;
class QVBoxLayout;

namespace workbench {

class BasicParameterPanel;
class ResourceManager;
class StudioEditCommand;
struct EditState;
struct ShellUi;
struct SpatialData;
struct ScalarRange;
struct StudioSession;

class MainWindow final : public QMainWindow {
  Q_OBJECT
 public:
  explicit MainWindow(bool persistSettings = true, QWidget* parent = nullptr,
                      const QString& workerProgram = {}, bool startInWorkflow = true);
  ~MainWindow() override;

  bool openPath(const QString& path, bool project = false);
  bool saveTo(const QString& path, bool copyOriginalData = false);
  bool openRelocatedProject(const QString& path, const QString& directory);
  bool run();
  bool runSelected();
  bool runNext();
  bool loadModel(const QString& path);
  QVector<DeliveryRecord> deliveryRecords(bool selectedOnly = false) const;
  QString exportResults(const QString& parentDirectory, bool annotated = true,
                        bool selectedOnly = false);
  void showBatchResults();
  void showCalibrationWizard();
  void showExampleProjects();
  bool openExampleProject(const QString& id);
  bool addStereoPairs(const QStringList& left, const QStringList& right,
                      const QString& calibration = {});
  void showStereoImport();
  bool addStructuredSequence(const QStringList& paths, const QString& model = {});
  void showStructuredImport();
  void showStructuredGenerator();
  void showCaptureManager();
  void showSampleInputs();
  bool setSampleInput(int sample, const QString& binding, const QStringList& paths, bool sequence);
  void showStructuredSequence(int index = -1, QWidget* browserParent = nullptr);
  bool renameCapture(int index, const QString& name);
  bool replaceStereoCalibration(const QVector<int>& indices, const QString& path);
  bool exportObservedPointCloud(const QString& path);
  bool loadCalibrationArtifact(const QString& path);
  bool setCalibrationBoard(const QString& path);
  bool importTemplate(const QString& path);
  bool exportTemplate(const QString& path, bool nativeModel = false);
  bool debugNode(const QString& id);
  bool selectBasicOperator(Algorithm tool);
  bool renameWorkflowNode(const QString& id, const QString& name);
  bool addImages(const QStringList& paths);
  bool activateImage(int index);
  void removeImages(bool clear = false);

  QStringList workflowNodeIds() const;
  QString debugNodeId() const;
  int imageCount() const;
  const Document& document() const;
  const Result& result() const;
  bool busy() const;
  quint64 revision() const;
  QString lastError() const;
  ImageView* imageView() const;
  NodeSettings rangeForNode(int index) const;
  const QVector<ModelResource>& modelResources() const;

 signals:
  void resultApplied();

 protected:
  void closeEvent(QCloseEvent* event) override;
  void showEvent(QShowEvent* event) override;
  void changeEvent(QEvent* event) override;
  bool nativeEvent(const QByteArray& type, void* message, long* result) override;

 private:
  friend class EditGuard;
  friend class StudioEditCommand;
  friend class ResourceManager;

  // Shell construction & layout
  void buildUi();
  void buildHeaderBar();
  void buildCenterWorkspace();
  QDockWidget* buildOperatorDock();
  void buildNodePreviewDock();
  void buildOutputDock(QDockWidget* resources);
  void buildStatusBar();
  void connectWorkflowSignals();
  void connectExecutionSignals();
  void buildMenus();
  void buildNodeLibrary(QWidget* libraryPage, QDockWidget* resources);
  void buildRangeUi(QVBoxLayout* layout, QWidget* parent);
  void buildGeometryUi(BasicParameterPanel& panel);
  void buildImageLayers(ImageView* target);
  void buildImageNavigation(ImageView* target);
  void setupSpatialUi();
  void rememberModeLayout();
  void restoreModeLayout();
  void restoreDefaultLayout();

  // Project, samples & async loading
  void newProject();
  bool confirmDiscard();
  void chooseImage();
  void chooseProject();
  void chooseSave(bool saveAs = false);
  void rememberProject(const QString& path);
  void refreshRecentProjects();
  QJsonObject projectConfiguration(const QString& path);
  void installProjectConfiguration(const QJsonObject& object, const QString& path);
  void installDocument(Document document);
  void storeActive();
  void activateImageAndRun(int index);
  void selectImages(bool selected);
  void refreshFilm();
  void syncInputTrack();
  bool confirmInputMerge(int source, int target);
  bool importSourceSamples(const QVector<SourceData>& cells, const QStringList& names);
  bool setSampleInputs(const QVector<int>& samples, const QString& binding,
                       const SourceData& sourceCell);
  void deleteManagedSamples(const QVector<int>& rows);
  void showResourceManager(const QString& binding = {}, int sample = -1);
  void showSequenceSnapshot(const Document& snapshot, QWidget* parent);
  void loadResources(const QString& title,
                     const std::function<void(const std::atomic_bool&)>& operation);

  // Workflow graph, parameters, ranges & spatial views
  void rememberTool(Algorithm tool, bool multiView = false);
  void setWorkflowMode(bool enabled);
  void refreshWorkflow();
  void workflowChanged();
  void refreshInputChoices();
  void addWorkflowNode(Algorithm tool, QPointF position,
                       int insertTarget = NodeIndex::PrimarySource,
                       int insertSource = NodeIndex::None, bool multiView = false);
  void removeWorkflowNode(int index);
  void connectWorkflowNode(int target, int source);
  void rewireWorkflowConnection(int oldTarget, int oldSource, int target, int source,
                                const QString& role);
  void disconnectWorkflowNode(int target, int source);
  void selectWorkflowInput(int target, int source);
  void bindGeometryInput(int target, int source, bool second);
  void bindNamedInput(int target, const QString& slot, int source, const QString& output);
  void chooseNamedInput(int target, const QString& slot, int source);
  void fillNamedInput(QComboBox* box, int target, const QString& slot);
  void syncParameters();
  void parametersChanged();
  void parametersChangedFrom(QObject* sourceWidget);
  void resetOperatorParameters();
  void updateParameterGuidance();
  void syncGeometryUi();
  void syncNodeSettings();
  void changeNodeScope(int choice);
  void rangeChanged(bool modelChange = false);
  bool trainingView() const;
  Roi currentNodeRoi() const;
  void applyDocumentRoi(const Roi& roi);
  void setReferenceImage(const QString& path = {}, int resource = -1);
  void updateRangeView();
  void refreshRangeContext();
  void normalizeModelOwnership();
  void refreshSpatialView(const std::shared_ptr<const SpatialData>& data);
  void selectSpatialRaster();
  void showResidualDisplay();
  void showDepthScale();
  ScalarRange depthScaleRange(int mode, int* ready = nullptr, int* selected = nullptr);
  ScalarRange cachedSpatialRange(const std::shared_ptr<const SpatialData>& data);

  // Execution, views, diagnostics & edit history
  bool startExecution(int throughStep);
  bool launchSnapshot(Document snapshot, int owner);
  bool beginBatch(bool single);
  void startNextImage();
  void stopExecution();
  void invalidate();
  void schedulePreview();
  void showResult(const Result& result);
  void inspectResult(const Result& result);
  void applyTrainedModels(const Result& result);
  void refreshExecutionTiming(bool clear = false);
  void setResultState(const QString& text, const char* state);
  void refreshNodeOutput();
  void updateViews();
  void syncViewTools();
  ImageView* activeImageView() const;
  int viewNodeIndex() const;
  bool viewPinnedElsewhere() const;
  void refreshViewIdentity();
  void setNodeViewFloating(bool floating);
  void samplePixel(ImageView* target, int row, int col);
  void selectResultObject(int index, bool focus = false);
  int selectedResultObject() const;
  void refreshProperties();
  void refreshNodeLibrary();
  void refreshContext();
  void refreshOperatorSearch();
  void requestNodeRename(int index);
  void refreshDiagnostics();
  void locateIssue();
  void updateActions();
  void setDirty(bool dirty);
  void log(const QString& text);
  void setOperatorStatus(const QString& state, const char* kind, const QString& detail = {});
  bool guard(const QString& context, const std::function<void()>& action, bool silent = false);
  void resetEditHistory();
  std::shared_ptr<EditState> captureEditState() const;
  void restoreEditState(const EditState& state);
  QString editMergeKey(const QString& field) const;

  std::unique_ptr<StudioSession> session_;
  std::unique_ptr<ShellUi> ui_;
};

}  // namespace workbench
