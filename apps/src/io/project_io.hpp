// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <QJsonObject>
#include <QVector>
#include <QStringList>
#include <atomic>

namespace workbench {
struct ProjectState;
QJsonObject projectStateJson(const ProjectState& state, const QString& path);

struct ProjectResource {
  QString path, fingerprint;
  bool pixels = false;
};

QJsonObject readProjectConfiguration(const QString& path);
// Resolve a stored resource relative to the selected project before file I/O.
QString resolveProjectResource(const QString& project, const QString& reference);
QJsonObject saveProjectAsset(const QString& project, const QByteArray& bytes,
                             const QString& suffix);
// Preserve resource identities when moving a configuration between directories.
QJsonObject rebaseProjectResources(const QJsonObject& object, const QString& source,
                                   const QString& target);
void writeProjectConfiguration(const QJsonObject& object, const QString& path);
// Copies referenced files byte-for-byte, then atomically commits an ordinary project.
void writeProjectWithOriginalData(const QJsonObject& object, const QString& path);
QVector<ProjectResource> projectResources(const QJsonObject& object, const QString& project,
                                          const std::atomic_bool* cancelled = nullptr);
QStringList missingProjectResources(const QJsonObject& object, const QString& project,
                                    const std::atomic_bool* cancelled = nullptr);
QJsonObject relocateProjectResources(const QJsonObject& object, const QString& project,
                                     const QString& searchRoot,
                                     const std::atomic_bool* cancelled = nullptr);
}  // namespace workbench
