// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "ui/shell/main_window.hpp"
#include "ui/shell/shell_state.hpp"
#include "ui/views/image_view.hpp"
#include "ui/widgets/basic_parameter_panel.hpp"
#include "ui/widgets/filmstrip_widget.hpp"
#include "ui/dialogs/sample_projects.hpp"
#include "ui/widgets/studio_controls.hpp"
#include "ui/views/model_view.hpp"
#include "ui/views/workflow_view.hpp"
#include <QActionGroup>
#include <QApplication>
#include <QDockWidget>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QLabel>
#include <QLayout>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QSplitter>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QUndoStack>
#include <QVBoxLayout>

namespace workbench {
void MainWindow::rememberProject(const QString& path) {
  if (!session_->persistSettings || path.isEmpty() || isBundledSamplePath(path)) return;
  QSettings settings;
  auto paths = settings.value("projects/recent").toStringList();
  paths.removeAll(path);
  paths.prepend(path);
  while (paths.size() > 8)
    paths.removeLast();
  settings.setValue("projects/recent", paths);
}

void MainWindow::refreshRecentProjects() {
  if (!ui_->recentProjectsMenu) return;
  ui_->recentProjectsMenu->clear();
  const auto paths = session_->persistSettings ? QSettings().value("projects/recent").toStringList()
                                               : QStringList{};
  for (const auto& path : paths) {
    auto* action = ui_->recentProjectsMenu->addAction(QFileInfo(path).fileName());
    action->setToolTip(path);
    action->setEnabled(QFileInfo::exists(path) && !busy());
    connect(action, &QAction::triggered, this, [this, path] {
      if (!busy() && confirmDiscard()) openPath(path, true);
    });
  }
  if (paths.isEmpty())
    ui_->recentProjectsMenu->addAction(QStringLiteral("暂无最近工程"))->setEnabled(false);
}

void MainWindow::buildMenus() {
  auto* file = ui_->mainMenu->addMenu(QStringLiteral("文件"));
  file->setObjectName("fileMenu");
  auto* newAction = file->addAction(studioIcon("new"), QStringLiteral("新建工程"));
  newAction->setObjectName("newProjectAction");
  newAction->setShortcut(QKeySequence::New);
  connect(newAction, &QAction::triggered, this, &MainWindow::newProject);
  auto* dataMenu = ui_->mainMenu->addMenu(QStringLiteral("数据"));
  auto* open = dataMenu->addAction(studioIcon("image"), QStringLiteral("添加图像…"));
  open->setObjectName("addImagesAction");
  open->setShortcut(QKeySequence("Ctrl+I"));
  connect(open, &QAction::triggered, this, &MainWindow::chooseImage);
  connect(findChild<QPushButton*>("addImagesButton"), &QPushButton::clicked, open,
          &QAction::trigger);
  auto* project = file->addAction(QStringLiteral("打开工程"));
  project->setObjectName("openProjectAction");
  project->setIcon(studioIcon("folder"));
  project->setShortcuts({QKeySequence::Open, QKeySequence("Ctrl+Shift+O")});
  connect(project, &QAction::triggered, this, &MainWindow::chooseProject);
  auto* stereoImport = dataMenu->addAction(QStringLiteral("导入双目图组…"));
  stereoImport->setObjectName("importStereoGroups");
  connect(stereoImport, &QAction::triggered, this, &MainWindow::showStereoImport);
  auto* structuredImport = dataMenu->addAction(QStringLiteral("导入结构光序列…"));
  structuredImport->setObjectName("importStructuredSequence");
  connect(structuredImport, &QAction::triggered, this, &MainWindow::showStructuredImport);
  if (auto* menu = findChild<QMenu*>("addDataMenu")) {
    menu->addAction(open);
    menu->addAction(stereoImport);
    menu->addAction(structuredImport);
  }
  auto* patterns = dataMenu->addAction(QStringLiteral("生成结构光投影图案…"));
  patterns->setObjectName("generateStructuredPatterns");
  connect(patterns, &QAction::triggered, this, &MainWindow::showStructuredGenerator);
  auto* captures = dataMenu->addAction(QStringLiteral("资源管理…"));
  captures->setObjectName("manageCaptureGroups");
  connect(captures, &QAction::triggered, this, &MainWindow::showCaptureManager);
  auto* sequence = dataMenu->addAction(QStringLiteral("浏览当前曝光序列…"));
  sequence->setObjectName("browseStructuredSequence");
  connect(dataMenu, &QMenu::aboutToShow, this, [this, sequence] {
    sequence->setEnabled(!session_->document.structuredFrames.isEmpty());
  });
  connect(sequence, &QAction::triggered, this, [this] {
    showStructuredSequence();
  });
  auto* exportCloud = dataMenu->addAction(QStringLiteral("导出当前点云…"));
  exportCloud->setObjectName("exportObservedCloud");
  connect(dataMenu, &QMenu::aboutToShow, this, [this, exportCloud] {
    exportCloud->setEnabled(!busy() && ui_->spatialView && !ui_->spatialView->points.isEmpty());
  });
  connect(exportCloud, &QAction::triggered, this, [this] {
    if (busy()) return;
    const auto path =
        QFileDialog::getSaveFileName(this, QStringLiteral("导出完整有效点云 / mm"),
                                     "point-cloud.ply", QStringLiteral("PLY 点云 (*.ply)"));
    if (!path.isEmpty()) exportObservedPointCloud(path);
  });
  ui_->saveAction = file->addAction(studioIcon("save"), QStringLiteral("保存工程"));
  ui_->saveAction->setShortcut(QKeySequence::Save);
  connect(ui_->saveAction, &QAction::triggered, this, [this] {
    chooseSave();
  });
  ui_->saveAsAction = file->addAction(QStringLiteral("另存工程"));
  connect(ui_->saveAsAction, &QAction::triggered, this, [this] {
    chooseSave(true);
  });
  file->addSeparator();
  auto* examples = file->addAction(studioIcon("examples"), QStringLiteral("示例工程"));
  examples->setObjectName("exampleProjectsAction");
  connect(examples, &QAction::triggered, this, &MainWindow::showExampleProjects);
  ui_->recentProjectsMenu = file->addMenu(QStringLiteral("最近工程"));
  ui_->recentProjectsMenu->setObjectName("recentProjectsMenu");
  connect(ui_->recentProjectsMenu, &QMenu::aboutToShow, this, &MainWindow::refreshRecentProjects);
  refreshRecentProjects();
  file->addSeparator();
  auto* quit = file->addAction(QStringLiteral("退出"));
  connect(quit, &QAction::triggered, this, &QWidget::close);
  auto* edit = ui_->mainMenu->addMenu(QStringLiteral("编辑"));
  ui_->undoAction = ui_->editHistory->createUndoAction(this, QStringLiteral("撤销"));
  ui_->redoAction = ui_->editHistory->createRedoAction(this, QStringLiteral("重做"));
  ui_->undoAction->setIcon(studioIcon("undo"));
  ui_->redoAction->setIcon(studioIcon("redo"));
  ui_->undoAction->setObjectName("undoAction");
  ui_->redoAction->setObjectName("redoAction");
  ui_->undoAction->setShortcut(QKeySequence::Undo);
  ui_->redoAction->setShortcuts({QKeySequence::Redo, QKeySequence("Ctrl+Shift+Z")});
  edit->addAction(ui_->undoAction);
  edit->addAction(ui_->redoAction);
  edit->addSeparator();
  auto* selectImages = edit->addAction(QStringLiteral("选择全部图像"));
  connect(selectImages, &QAction::triggered, this, [this] {
    this->selectImages(true);
  });
  auto* removeImages = edit->addAction(QStringLiteral("移除选中图像"));
  connect(removeImages, &QAction::triggered, this, [this] {
    this->removeImages();
  });
  auto* view = ui_->mainMenu->addMenu(QStringLiteral("视图"));
  view->setObjectName("viewMenu");
  auto* modes = view->addMenu(QStringLiteral("工作模式"));
  modes->setObjectName("workModeMenu");
  view->addSeparator();
  auto* fit = view->addAction(QStringLiteral("适应活动视图"));
  fit->setObjectName("fitActiveViewAction");
  fit->setShortcut(QKeySequence("F"));
  connect(fit, &QAction::triggered, this, [this] {
    auto* model = session_->workflowMode ? ui_->nodeModelView : ui_->modelView;
    auto* focus = QApplication::focusWidget();
    if (model && model->isVisible() && (model == focus || model->isAncestorOf(focus))) {
      model->resetCamera();
      return;
    }
    if (session_->workflowMode && !ui_->nodeView->hasFocus())
      ui_->workflowView->fitGraph();
    else
      (session_->workflowMode ? ui_->nodeView : ui_->view)->fitImage();
  });
  auto* actual = view->addAction(QStringLiteral("图像原始大小 1:1"));
  actual->setObjectName("actualSizeAction");
  actual->setShortcut(QKeySequence("Ctrl+1"));
  connect(actual, &QAction::triggered, this, [this] {
    (session_->workflowMode ? ui_->nodeView : ui_->view)->actualSize();
  });
  ui_->overlayAction = view->addAction(QStringLiteral("显示结果元素"));
  ui_->overlayAction->setCheckable(true);
  ui_->overlayAction->setChecked(true);
  connect(ui_->overlayAction, &QAction::toggled, this, [this](bool visible) {
    (session_->workflowMode ? ui_->nodeView : ui_->view)->setOverlayVisible(visible);
  });
  for (auto* dock : findChildren<QDockWidget*>())
    view->addAction(dock->toggleViewAction());
  auto* redock = view->addAction(QStringLiteral("停靠视图"));
  redock->setObjectName("dockNodeViewAction");
  redock->setEnabled(ui_->nodeOutputDock->isFloating());
  connect(redock, &QAction::triggered, this, [this] {
    if (!session_->workflowMode) setWorkflowMode(true);
    setNodeViewFloating(false);
  });
  auto* reset = view->addAction(QStringLiteral("恢复默认布局"));
  reset->setObjectName("restoreLayoutAction");
  connect(reset, &QAction::triggered, this, &MainWindow::restoreDefaultLayout);
  auto* workbench = modes->addAction(QStringLiteral("工作台"));
  auto* workflow = modes->addAction(QStringLiteral("工作流"));
  modes->insertAction(workbench, workflow);
  workbench->setObjectName("workbenchModeAction");
  workflow->setObjectName("workflowModeAction");
  workbench->setCheckable(true);
  workflow->setCheckable(true);
  workbench->setChecked(true);
  auto* modeGroup = new QActionGroup(this);
  modeGroup->addAction(workbench);
  modeGroup->addAction(workflow);
  connect(workbench, &QAction::triggered, this, [this] {
    setWorkflowMode(false);
  });
  connect(workflow, &QAction::triggered, this, [this] {
    setWorkflowMode(true);
  });
  auto* execution = ui_->mainMenu->addMenu(QStringLiteral("执行"));
  auto* toolsMenu = ui_->mainMenu->addMenu(QStringLiteral("工具"));
  dataMenu->removeAction(patterns);
  toolsMenu->addAction(patterns);
  auto* report = execution->addAction(QStringLiteral("批量结果与导出…"));
  report->setObjectName("batchResultsAction");
  connect(report, &QAction::triggered, this, &MainWindow::showBatchResults);
  auto* calibrationAction = toolsMenu->addAction(QStringLiteral("相机标定…"));
  calibrationAction->setObjectName("cameraCalibrationAction");
  connect(calibrationAction, &QAction::triggered, this, &MainWindow::showCalibrationWizard);
  toolsMenu->addSeparator();
  auto* roiMenu = toolsMenu->addMenu(QStringLiteral("ROI 绘制"));
  auto* group = new QActionGroup(this);
  group->setExclusive(true);
  auto makeTool = [this, group, roiMenu](const QString& title, const QString& icon, const char* key,
                                         ImageView::Tool tool) {
    auto* a = roiMenu->addAction(studioIcon(icon), title);
    a->setCheckable(true);
    a->setShortcut(QKeySequence(key));
    group->addAction(a);
    connect(a, &QAction::triggered, this, [this, tool] {
      (session_->workflowMode ? ui_->nodeView : ui_->view)->setTool(tool);
    });
    return a;
  };
  ui_->panAction = makeTool(QStringLiteral("平移"), "pan", "V", ImageView::Tool::Pan);
  ui_->selectAction =
      makeTool(QStringLiteral("选择 / 调整 ROI"), "select", "S", ImageView::Tool::Select);
  ui_->selectAction->setChecked(true);
  ui_->rectangleAction =
      makeTool(QStringLiteral("矩形 ROI"), "rect", "R", ImageView::Tool::Rectangle);
  ui_->circleAction = makeTool(QStringLiteral("圆 ROI"), "circle", "C", ImageView::Tool::Circle);
  ui_->clearRoiAction = roiMenu->addAction(QStringLiteral("清除 ROI"));
  ui_->clearRoiAction->setToolTip(QStringLiteral("箭头模式选中 ROI 后可按 Delete 删除"));
  connect(ui_->clearRoiAction, &QAction::triggered, this, [this] {
    applyDocumentRoi({});
  });
  buildImageNavigation(ui_->view);
  ui_->runAction = execution->addAction(studioIcon("play"), QStringLiteral("连续运行"));
  ui_->runAction->setObjectName("runAction");
  ui_->runAction->setShortcut(QKeySequence("Shift+F5"));
  connect(ui_->runAction, &QAction::triggered, this, [this] {
    runSelected();
  });
  ui_->singleRunAction = execution->addAction(studioIcon("step"), QStringLiteral("单次运行"));
  ui_->singleRunAction->setObjectName("singleRunAction");
  ui_->singleRunAction->setShortcut(QKeySequence("Ctrl+F5"));
  ui_->singleRunAction->setToolTip(QStringLiteral("处理下一项勾选数据，末尾回到第一项（Ctrl+F5）"));
  connect(ui_->singleRunAction, &QAction::triggered, this, [this] {
    runNext();
  });
  ui_->currentRunAction =
      execution->addAction(studioIcon("run-current"), QStringLiteral("运行当前"));
  ui_->currentRunAction->setObjectName("runCurrentAction");
  ui_->currentRunAction->setShortcut(QKeySequence("F5"));
  ui_->currentRunAction->setToolTip(QStringLiteral("处理当前显示的数据（F5）"));
  execution->insertAction(ui_->singleRunAction, ui_->currentRunAction);
  connect(ui_->currentRunAction, &QAction::triggered, this, [this] {
    run();
  });
  ui_->autoPreviewAction = execution->addAction(QStringLiteral("自动预览当前数据"));
  ui_->autoPreviewAction->setObjectName("autoPreviewAction");
  ui_->autoPreviewAction->setCheckable(true);
  ui_->autoPreviewAction->setChecked(true);
  connect(ui_->autoPreviewAction, &QAction::toggled, this, [this](bool enabled) {
    if (!enabled) {
      ui_->autoPreview->stop();
      updateActions();
    }
  });
  ui_->cancelAction = execution->addAction(studioIcon("stop"), QStringLiteral("停止"));
  ui_->cancelAction->setObjectName("stopAction");
  ui_->cancelAction->setShortcut(QKeySequence("F6"));
  connect(ui_->cancelAction, &QAction::triggered, this, &MainWindow::stopExecution);
  auto* help = ui_->mainMenu->addMenu(QStringLiteral("帮助"));
  auto* usage = help->addAction(QStringLiteral("操作说明"));
  connect(usage, &QAction::triggered, this, [this] {
    QMessageBox::information(
        this, QStringLiteral("操作说明"),
        QStringLiteral("可在执行菜单关闭自动预览，参数或 ROI 变动后按 F5 运行当前。连续运行（Shift+"
                       "F5）完成一轮所选数据，单次运行（Ctrl+F5）处理下一项勾选数据，使"
                       "用当前算子/流程参数和各图自己的 "
                       "ROI。停止（F6）取消当前任务及剩余队列。\n\n"
                       "点击胶片上半部缩略图切换显示；点击下半部名称独立多选。运行期间不"
                       "能"
                       "切图或改变选择。上半部蓝框表示当前显示，金框表示处理中，下半部绿"
                       "色"
                       "框表示选中。\n\n"
                       "S 选择 ROI，V 平移，R/C 绘制矩形/圆；方向键微调，Shift "
                       "加速，Esc "
                       "取消，Delete 删除。中键或空格临时平移，滚轮缩放，F 适应，Ctrl+1 "
                       "原始大小。\n\n"
                       "工作流：从左侧拖入算子，拖动端口连线或改接；点击输入端口或右侧输"
                       "入"
                       "框选择图像源。选中节点或连线按 Delete "
                       "删除，也可右键操作。右侧分隔条可调预览高度。\n\n"
                       "2D、3D 可分别或同时显示。3D 导入 PLY/MVKit "
                       "点云，左键旋转、中键/右键平移、滚轮缩放；只显示实际模型点，不将 "
                       "2D 图像转换为伪 3D。"));
  });
  auto* about = help->addAction(QStringLiteral("关于 MV Studio"));
  connect(about, &QAction::triggered, this, [this] {
    QMessageBox::information(
        this, "MV Studio",
        QStringLiteral("Qt %1 · MVKit %2\n自有代码 Apache-2.0；Qt 许可见 third-party "
                       "目录。\n工作流支持拖拽节点、自由连线及图像分支拓扑执行。")
            .arg(QString::fromLatin1(qVersion()), QCoreApplication::applicationVersion()));
  });
  auto* toolbar = ui_->mainToolbar;
  toolbar->addAction(newAction);
  toolbar->addAction(project);
  toolbar->addAction(ui_->saveAction);
  toolbar->addAction(examples);
  toolbar->addSeparator();
  toolbar->addAction(ui_->undoAction);
  toolbar->addAction(ui_->redoAction);
  toolbar->addSeparator();
  ui_->view2d = toolbar->addAction(studioIcon("view-2d"), QStringLiteral("2D"));
  ui_->view3d = toolbar->addAction(studioIcon("cube"), QStringLiteral("3D"));
  ui_->view2d->setObjectName("view2DAction");
  ui_->view3d->setObjectName("view3DAction");
  for (auto* action : {ui_->view2d, ui_->view3d}) {
    action->setCheckable(true);
    connect(action, &QAction::triggered, this, &MainWindow::updateViews);
  }
  ui_->view2d->setChecked(true);
  ui_->view2d->setToolTip(QStringLiteral("显示 2D 图像 / 工作流；可与 3D 同时开启"));
  ui_->view3d->setToolTip(QStringLiteral("显示 3D 点云；可与 2D 同时开启"));
  auto* layoutMenu = new QMenu(this);
  layoutMenu->setObjectName("layoutMenu");
  auto* resetLayout = layoutMenu->addAction(QStringLiteral("恢复默认布局"));
  resetLayout->setObjectName("resetLayoutAction");
  connect(resetLayout, &QAction::triggered, this, &MainWindow::restoreDefaultLayout);
  auto* saveLayout = layoutMenu->addAction(QStringLiteral("保存当前布局"));
  saveLayout->setObjectName("saveLayoutAction");
  connect(saveLayout, &QAction::triggered, this, [this] {
    QSettings s;
    s.setValue("window/customLayout-v6", saveState(4));
    s.setValue("window/customViews", ui_->views->saveState());
    s.setValue("window/customSpatialViews", ui_->spatialViews->saveState());
  });
  auto* loadLayout = layoutMenu->addAction(QStringLiteral("加载已保存布局"));
  loadLayout->setObjectName("loadLayoutAction");
  connect(loadLayout, &QAction::triggered, this, [this] {
    QSettings s;
    const auto state = s.value("window/customLayout-v6").toByteArray();
    if (!state.isEmpty()) restoreState(state, 4);
    ui_->nodeOutputDock->setVisible(session_->workflowMode);
    ui_->views->restoreState(s.value("window/customViews").toByteArray());
    ui_->spatialViews->restoreState(s.value("window/customSpatialViews").toByteArray());
    rememberModeLayout();
  });
  auto* layoutButton = new QToolButton(toolbar);
  layoutButton->setObjectName("layoutButton");
  layoutButton->setIcon(studioIcon("layout"));
  layoutButton->setText(QStringLiteral("布局"));
  layoutButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
  layoutButton->setToolTip(QStringLiteral("布局"));
  layoutButton->setAccessibleName(QStringLiteral("布局"));
  layoutButton->setPopupMode(QToolButton::InstantPopup);
  layoutButton->setMenu(layoutMenu);
  toolbar->addWidget(layoutButton);
  auto* spring = new QWidget(toolbar);
  spring->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
  toolbar->addWidget(spring);
  toolbar->addAction(ui_->cancelAction);
  toolbar->addAction(ui_->singleRunAction);
  toolbar->addAction(ui_->runAction);
  if (auto* button = qobject_cast<QToolButton*>(toolbar->widgetForAction(ui_->runAction))) {
    button->setObjectName("primaryTool");
    button->setIconSize(QSize(20, 20));
    button->setIcon(
        studioIcon("play", ui_->runAction->isEnabled() ? QColor(Qt::white) : QColor("#9ca8b8")));
    button->setText(ui_->runAction->text());
    connect(ui_->runAction, &QAction::changed, button, [this, button] {
      button->setIcon(
          studioIcon("play", ui_->runAction->isEnabled() ? QColor(Qt::white) : QColor("#9ca8b8")));
      button->setText(ui_->runAction->text());
    });
  }
  for (auto* action : toolbar->actions())
    if (auto* button = qobject_cast<QToolButton*>(toolbar->widgetForAction(action))) {
      button->setToolButtonStyle(Qt::ToolButtonIconOnly);
      button->setIconSize(QSize(20, 20));
      button->setFixedSize(36, 32);
    }
  for (auto* action : {ui_->view2d, ui_->view3d})
    if (auto* button = qobject_cast<QToolButton*>(toolbar->widgetForAction(action))) {
      button->setProperty("viewToggle", true);
      button->setFixedSize(32, 32);
    }
  for (auto* action : {ui_->cancelAction, ui_->singleRunAction, ui_->runAction}) {
    auto* button = qobject_cast<QToolButton*>(toolbar->widgetForAction(action));
    button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    button->setText(action->text());
    button->setFixedSize(action == ui_->cancelAction ? 66
                         : action == ui_->runAction  ? 128
                                                     : 100,
                         action == ui_->runAction ? 34 : 32);
    if (action == ui_->singleRunAction) button->setObjectName("singleRunTool");
    if (action == ui_->cancelAction) button->setObjectName("stopTool");
  }
  ui_->mainMenu->ensurePolished();
  // Fusion adds a horizontal menu margin in addition to the item padding.
  // Align visible project text with the actual first menu item, not just
  // the two containers' edges.
  findChild<QWidget*>("projectInfo")
      ->layout()
      ->setContentsMargins(
          ui_->mainMenu->actionGeometry(ui_->mainMenu->actions().first()).left() + 8, 0, 0, 0);
}
}  // namespace workbench
