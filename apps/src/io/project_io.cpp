// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#include "io/project_io.hpp"
#include "model/document.hpp"
#include "model/project_state.hpp"
#include "operators/operator_registry.hpp"
#include "operators/range_model.hpp"
#include "model/metadata_limits.hpp"
#include <QCryptographicHash>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QMap>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSet>
#include <functional>
#include <stdexcept>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "io/document_json.hpp"
#endif
namespace workbench {
namespace {
void require(bool ok, const QString& message) {
  if (!ok) throw std::runtime_error(message.toUtf8().constData());
}

QString pathKey(QString path) {
#ifdef Q_OS_WIN
  return path.toCaseFolded();
#else
  return path;
#endif
}
#ifdef Q_OS_WIN
QString uncRoot(const QString& path) {
  if (!path.startsWith("//")) return {};
  const auto parts = path.mid(2).split('/');
  if (parts.size() < 2 || parts[0].isEmpty() || parts[1].isEmpty() || parts[0] == "." ||
      parts[0] == "?" || parts[1] == "." || parts[1] == "..")
    return {};
  return pathKey("//" + parts[0] + "/" + parts[1]);
}

// Probe components before inspecting descendants. Both attribute queries
// describe the link itself.
bool verifyWindowsResourceComponent(const QString& path, bool traversalOnly) {
  auto native = QDir::toNativeSeparators(path);
  native = native.startsWith("\\\\") ? "\\\\?\\UNC\\" + native.mid(2) : "\\\\?\\" + native;
  const auto name = reinterpret_cast<LPCWSTR>(native.utf16());
  const auto flags = GetFileAttributesW(name);
  if (flags == INVALID_FILE_ATTRIBUTES) {
    const auto error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return false;
    if (error == ERROR_ACCESS_DENIED && traversalOnly) return true;
    require(false,
            QStringLiteral("无法验证工程资源路径（Windows 错误 %1）：%2").arg(error).arg(path));
  }
  if (!(flags & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
  const auto redirectError =
      QStringLiteral("工程资源路径不支持此链接或重解析点，请使用实际路径：") + path;
  WIN32_FIND_DATAW entry{};
  const auto search = FindFirstFileW(name, &entry);
  require(search != INVALID_HANDLE_VALUE, redirectError);
  FindClose(search);
  require(!IsReparseTagNameSurrogate(entry.dwReserved0), redirectError);
  return true;
}
#endif
void checkResourcePath(const QString& project, const QString& absolutePath
#ifdef Q_OS_WIN
                       ,
                       bool inspectExternal
#endif
) {
  const auto paths = absolutePath.split('/');
  const auto projectName = pathKey(QFileInfo(project).fileName());
#ifdef Q_OS_WIN
  const auto projectDirectory = pathKey(QDir::cleanPath(QFileInfo(project).absolutePath()));
#endif
  QString current;
  bool managed = false;
  for (int i = 0; i < paths.size(); ++i) {
    if (i) current += '/';
    current += paths[i];
    const auto name = pathKey(paths[i]);
    managed = managed || name.endsWith(".mvproj.assets") || name.endsWith(".mvproj.data") ||
              name == projectName + ".assets" || name == projectName + ".data";
#ifdef Q_OS_WIN
    // Opening the project already traverses its ancestors. Allow traversal
    // without metadata access only on this shared prefix, above the project
    // directory. Managed assets and unrelated prefixes must remain inspectable.
    const bool traversalOnly = !managed && projectDirectory.startsWith(pathKey(current) + '/');
    if ((managed || (inspectExternal && i > 0 && !name.isEmpty())) &&
        !verifyWindowsResourceComponent(current, traversalOnly))
      return;
#else
    if (managed)
      require(!QFileInfo(current).isSymLink(),
              QStringLiteral("工程资源目录内不支持链接或重解析点：") + current);
#endif
  }
}

using Rewrite = std::function<QString(const QString&, const QString&, bool)>;

QJsonValue references(QJsonValue value, const Rewrite& rewrite, const QString& location = {}) {
  if (value.isArray()) {
    auto array = value.toArray();
    for (int i = 0; i < array.size(); ++i)
      array[i] = references(array[i], rewrite, location + "/" + QString::number(i));
    return array;
  }
  if (!value.isObject()) return value;
  auto object = value.toObject();
  auto apply = [&](const char* field, const QString& hash, bool pixels) {
    const auto path = object.value(field).toString();
    if (!path.isEmpty()) object[field] = rewrite(path, hash, pixels);
  };
  if (object.value("format") == "mvkit-workbench") {
    const auto capture = object.value("capture").toObject();
    auto hash = object.value("imagePixelSha256").toString();
    if (hash.isEmpty()) hash = capture["leftSha"].toString(capture["referenceSha"].toString());
    if (hash.isEmpty() && !capture["frames"].toArray().isEmpty())
      hash = capture["frames"].toArray().first().toObject()["sha256"].toString();
    if (hash.isEmpty())
      for (const auto& input : object.value("sourceInputs").toObject()) {
        const auto cell = input.toObject();
        const auto files = cell["files"].toArray(), keys = cell["keys"].toArray();
        for (int i = 0; i < files.size() && i < keys.size(); ++i)
          if (files[i] == object.value("image")) hash = keys[i].toString();
      }
    apply("image", hash, true);
  }
  if (object.value("algorithm").isString()) apply("template", {}, false);
  if (object.value("boardData").toString().isEmpty())
    apply("boardPath", object.value("boardSha").toString(), false);
  if (object.value("kind") == "stereo") apply("right", object.value("rightSha").toString(), true);
  if (object.value("file").isString() && object.value("sha256").isString())
    apply("file", object.value("sha256").toString(), location.contains("/frames/"));
  if (object.value("files").isArray() && object.value("keys").isArray()) {
    auto files = object.value("files").toArray();
    const auto hashes = object.value("keys").toArray();
    for (int i = 0; i < files.size() && i < hashes.size(); ++i)
      if (files[i].isString() && !files[i].toString().isEmpty())
        files[i] = rewrite(files[i].toString(), hashes[i].toString(), true);
    object["files"] = files;
  }
  for (const auto& key : object.keys())
    if (object[key].isObject() || object[key].isArray())
      object[key] = references(object[key], rewrite, location + "/" + key);
  return object;
}

QString digest(const QString& path, bool pixels) {
  if (pixels) return loadImage(path).pixelKey;
  QFile file(path);
  require(file.open(QIODevice::ReadOnly), QStringLiteral("无法读取资源：") + path);
  QCryptographicHash hash(QCryptographicHash::Sha256);
  require(hash.addData(&file), QStringLiteral("资源校验失败：") + path);
  return QString::fromLatin1(hash.result().toHex());
}
}  // namespace

QString resolveProjectResource(const QString& project, const QString& reference) {
  const auto ref = QDir::fromNativeSeparators(reference);
  require(!ref.isEmpty() && !ref.contains(QChar::Null) && !ref.startsWith(':'),
          QStringLiteral("工程资源路径无效：") + reference);
  const auto projectPath = QFileInfo(project).absoluteFilePath();
  const auto parent = QFileInfo(projectPath).absoluteDir();
#ifdef Q_OS_WIN
  const auto projectShare = uncRoot(projectPath);
  const bool drivePath = ref.size() >= 3 && ref[0].isLetter() && ref.mid(1, 2) == ":/";
  const bool uncPath = ref.startsWith("//");
  auto checkShare = [&](const QString& path) {
    require(!projectShare.isEmpty() && uncRoot(path) == projectShare,
            QStringLiteral("工程资源只能引用工程所在的网络共享：") + reference);
  };
  if (uncPath) checkShare(ref);
  require((!ref.startsWith('/') || uncPath) && !ref.mid(drivePath ? 2 : 0).contains(':'),
          QStringLiteral("工程资源路径无效：") + reference);
  for (const auto& part : ref.split('/')) {
    require(part == "." || part == ".." || (!part.endsWith('.') && !part.endsWith(' ')),
            QStringLiteral("工程资源路径包含不明确的文件名：") + reference);
    require(!part.endsWith(".lnk", Qt::CaseInsensitive),
            QStringLiteral("工程资源需使用实际路径，请替换快捷方式：") + reference);
  }
#endif
  const auto absolutePath = QDir::cleanPath(parent.absoluteFilePath(ref));
#ifdef Q_OS_WIN
  bool inspectExternal = false;
  if (absolutePath.startsWith("//")) {
    checkShare(absolutePath);
  } else if (absolutePath.size() >= 3 && absolutePath[1] == ':') {
    const auto root = QDir::toNativeSeparators(absolutePath.left(3));
    const bool remote = GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16())) == DRIVE_REMOTE;
    require(!remote || pathKey(absolutePath.left(2)) == pathKey(projectPath.left(2)),
            QStringLiteral("工程资源引用了其他位置的网络驱动器：") + reference);
    inspectExternal = !remote;
  }
  checkResourcePath(projectPath, absolutePath, inspectExternal);
#else
  checkResourcePath(projectPath, absolutePath);
#endif
  return absolutePath;
}

QJsonObject saveProjectAsset(const QString& project, const QByteArray& bytes,
                             const QString& suffix) {
  const auto folder = QFileInfo(project).fileName() + ".assets";
  const auto hash =
      QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
  const auto relative = folder + "/" + hash + suffix;
  const auto target = resolveProjectResource(project, relative);
  require(QDir().mkpath(QFileInfo(target).absolutePath()),
          QStringLiteral("无法创建工程资源目录：") + target);
  const QFileInfo existing(target);
  if (existing.exists()) {
    require(existing.isFile() && existing.size() == bytes.size() && digest(target, false) == hash,
            QStringLiteral("已有工程资源损坏：") + target);
  } else {
    QSaveFile file(target);
    require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit(),
            QStringLiteral("无法保存工程资源：") + target);
  }
  return {{"file", relative}, {"sha256", hash}};
}

QJsonObject projectStateJson(const ProjectState& state, const QString& path) {
  require(state.workflow.size() <= 32 && state.nodeIds.size() == state.workflow.size() &&
              state.nodeNames.size() == state.workflow.size(),
          QStringLiteral("流程身份数量无效"));
  QJsonArray resources, flow, sources, links, positions, shared, basic;
  QSet<QString> identities;
  for (const auto& sample : state.samples) {
    require(!sample.id.isEmpty() && sample.id.size() <= 128 && !identities.contains(sample.id),
            QStringLiteral("样本身份无效或重复"));
    identities.insert(sample.id);
    auto document = sample.document;
    document.nodeSettings.resize(state.workflow.size());
    document.rangeOverrides.resize(state.workflow.size());
    document.workbenchRanges.resize(toolSlotCount);
    document.workbenchOverrides.resize(toolSlotCount);
    auto entry = projectJson(document, path, true);
    entry["resourceId"] = sample.id;
    entry["imagePixelSha256"] = document.pixelKey;
    entry["runSelected"] = sample.selected;
    resources.append(entry);
  }
  for (const auto& p : state.workflow)
    flow.append(QJsonObject{{"parameters", parametersJson(p, path)}});
  for (int input : state.inputs)
    sources.append(input);
  for (const auto& row : state.links) {
    QJsonArray array;
    for (int source : row)
      array.append(source);
    links.append(array);
  }
  for (const auto& point : state.view.positions)
    positions.append(QJsonArray{point.x(), point.y()});
  for (const auto& settings : state.sharedRanges)
    shared.append(nodeSettingsJson(settings));
  for (const auto& settings : state.basicRanges)
    basic.append(nodeSettingsJson(settings));
  return {{"format", "mvkit-studio"},
          {"version", studioProjectVersion},
          {"angleConvention", "image-clockwise"},
          {"images", resources},
          {"workflow", flow},
          {"workflowInputs", sources},
          {"workflowLinks", links},
          {"workflowOutput", state.output},
          {"nodeIds", QJsonArray::fromStringList(state.nodeIds)},
          {"nodeAliases",
           QJsonArray::fromStringList(workflowNodeNames(state.workflow, state.nodeNames))},
          {"sharedRanges", shared},
          {"workbenchRanges", basic},
          {"basicParameters", parametersJson(state.basicParameters, path)},
          {"models", saveModels(state.models, path)},
          {"active", state.view.active},
          {"selectedNode", state.view.selectedNode},
          {"debugNodeId", state.view.debugNodeId},
          {"activeInput", state.view.inputKey},
          {"inputTracks", state.view.preferredInputs},
          {"mode", state.view.mode},
          {"workflowPositions", positions}};
}

QJsonObject readProjectConfiguration(const QString& path) {
  QFile file(path);
  require(file.open(QIODevice::ReadOnly) && file.size() <= metadataByteLimit,
          QStringLiteral("无法读取工程，或工程配置超过128 MiB：") + path);
  QJsonParseError error;
  const auto json = QJsonDocument::fromJson(file.readAll(), &error);
  require(error.error == QJsonParseError::NoError && json.isObject(),
          QStringLiteral("工程JSON无效：") + error.errorString());
  const auto project = json.object();
  require(
      project["format"] == "mvkit-studio" && project["version"] == studioProjectVersion,
      QStringLiteral("不支持的工程格式或版本，需要 MV Studio 工程 v%1").arg(studioProjectVersion));
  return project;
}

void writeProjectConfiguration(const QJsonObject& object, const QString& path) {
  const auto bytes = QJsonDocument(object).toJson();
  require(bytes.size() <= metadataByteLimit, QStringLiteral("工程配置超过128 MiB"));
  QSaveFile file(path);
  require(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit(),
          QStringLiteral("工程写入失败：") + file.errorString());
}

void writeProjectWithOriginalData(const QJsonObject& object, const QString& path) {
  const QDir parent = QFileInfo(path).absoluteDir();
  const auto directory = resolveProjectResource(path, QFileInfo(path).fileName() + ".data");
  const bool existed = QFileInfo::exists(directory);
  require(QDir().mkpath(directory), QStringLiteral("无法创建工程数据目录：") + directory);
  QStringList created, createdDirectories;
  QMap<QString, QString> copies;
  try {
    const auto copied =
        references(object, [&](const QString& file, const QString& fingerprint, bool pixels) {
          const auto source = resolveProjectResource(path, file);
          if (!fingerprint.isEmpty())
            require(digest(source, pixels) == fingerprint,
                    QStringLiteral("原始数据已改变，请重新加载后再保存：") + source);
          const auto sourceKey = pathKey(source);
          if (copies.contains(sourceKey)) return copies[sourceKey];
          const auto hash = digest(source, false);
          const auto bucket = QDir(directory).filePath(hash);
          const auto target =
              resolveProjectResource(path, QDir(bucket).filePath(QFileInfo(source).fileName()));
          if (!QFileInfo::exists(bucket)) {
            require(QDir().mkdir(bucket), QStringLiteral("无法创建工程资源目录：") + bucket);
            createdDirectories.append(bucket);
          }
          if (QFileInfo::exists(target)) {
            require(digest(target, false) == hash, QStringLiteral("已有工程数据损坏：") + target);
          } else {
            QFile input(source);
            require(input.open(QIODevice::ReadOnly), QStringLiteral("无法读取原始数据：") + source);
            QSaveFile output(target);
            require(output.open(QIODevice::WriteOnly),
                    QStringLiteral("无法复制原始数据：") + target);
            while (!input.atEnd()) {
              const auto block = input.read(1024 * 1024);
              require(!block.isEmpty() && output.write(block) == block.size(),
                      QStringLiteral("原始数据复制失败：") + source);
            }
            require(input.error() == QFile::NoError && output.commit(),
                    QStringLiteral("原始数据复制失败：") + source);
            created.append(target);
            require(digest(target, false) == hash, QStringLiteral("复制后数据校验失败：") + source);
          }
          if (!fingerprint.isEmpty())
            require(digest(target, pixels) == fingerprint,
                    QStringLiteral("复制的数据与当前工程不符：") + source);
          const auto relative = parent.relativeFilePath(target);
          copies.insert(sourceKey, relative);
          return relative;
        }).toObject();
    writeProjectConfiguration(copied, path);
  } catch (...) {
    for (const auto& file : created)
      QFile::remove(file);
    for (const auto& createdDirectory : createdDirectories)
      QDir().rmdir(createdDirectory);
    if (!existed) QDir().rmdir(directory);
    throw;
  }
}

QJsonObject rebaseProjectResources(const QJsonObject& object, const QString& source,
                                   const QString& target) {
  return references(object,
                    [&](const QString& file, const QString&, bool) {
                      const auto ref = QFileInfo(target).absoluteDir().relativeFilePath(
                          resolveProjectResource(source, file));
                      resolveProjectResource(target, ref);
                      return ref;
                    })
      .toObject();
}

QVector<ProjectResource> projectResources(const QJsonObject& object, const QString& project,
                                          const std::atomic_bool* cancelled) {
  QVector<ProjectResource> result;
  QSet<QString> seen;
  references(object, [&](const QString& file, const QString& hash, bool pixels) {
    if (cancelled && cancelled->load()) return file;
    const auto path = resolveProjectResource(project, file),
               key = pathKey(path) + "|" + hash + (pixels ? "|pixels" : "|bytes");
    if (!seen.contains(key)) {
      seen.insert(key);
      result.append({path, hash, pixels});
    }
    return file;
  });
  return result;
}

QStringList missingProjectResources(const QJsonObject& object, const QString& project,
                                    const std::atomic_bool* cancelled) {
  QStringList result;
  for (const auto& resource : projectResources(object, project, cancelled)) {
    if (cancelled && cancelled->load()) return {};
    if (!QFileInfo::exists(resource.path) && !result.contains(resource.path))
      result.append(resource.path);
  }
  return result;
}

QJsonObject relocateProjectResources(const QJsonObject& object, const QString& project,
                                     const QString& searchRoot, const std::atomic_bool* cancelled) {
  if (cancelled && cancelled->load()) return object;
  const auto root = QFileInfo(searchRoot).canonicalFilePath();
  require(!root.isEmpty() && QFileInfo(root).isDir(), QStringLiteral("请选择可读取的资源根目录"));
  const auto prefix = pathKey(root).endsWith('/') ? pathKey(root) : pathKey(root) + "/";
  QMap<QString, QStringList> index;
  QDirIterator files(root, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
  int count = 0;
  while (files.hasNext()) {
    if (cancelled && cancelled->load()) return object;
    files.next();
    const auto canonical = files.fileInfo().canonicalFilePath();
    if (canonical.isEmpty() || !pathKey(canonical).startsWith(prefix)) continue;
    require(++count <= 100000, QStringLiteral("搜索目录超过100000个文件，请缩小资源目录"));
    index[files.fileInfo().fileName().toCaseFolded()] << canonical;
  }
  QMap<QString, QString> replacements;
  for (const auto& resource : projectResources(object, project, cancelled)) {
    if (cancelled && cancelled->load()) return object;
    if (QFileInfo::exists(resource.path)) continue;
    require(resource.fingerprint.size() == 64,
            QStringLiteral(
                "缺失资源没有有效指纹，不能自动猜测同名文件；请恢复原路径或重新加载原始数据：") +
                resource.path);
    auto candidates = index.value(QFileInfo(resource.path).fileName().toCaseFolded());
    candidates.sort();
    QString match;
    for (const auto& candidate : candidates) {
      if (cancelled && cancelled->load()) return object;
      try {
        if (digest(candidate, resource.pixels) == resource.fingerprint) {
          match = candidate;
          break;
        }
      } catch (const std::exception&) {}
    }
    require(
        !match.isEmpty(),
        QStringLiteral("未找到名称及内容指纹一致的资源（同名异内容不会替换）：") + resource.path);
    const auto key = pathKey(resource.path);
    require(!replacements.contains(key) || replacements[key] == match,
            QStringLiteral("同一路径的资源指纹冲突：") + resource.path);
    replacements[key] = match;
  }
  return references(object,
                    [&](const QString& file, const QString&, bool) {
                      const auto key = pathKey(resolveProjectResource(project, file));
                      if (!replacements.contains(key)) return file;
                      const auto ref =
                          QFileInfo(project).absoluteDir().relativeFilePath(replacements[key]);
                      resolveProjectResource(project, ref);
                      return ref;
                    })
      .toObject();
}
}  // namespace workbench
