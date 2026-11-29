// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <memory>

#include "model/spatial_data.hpp"

namespace workbench {

struct Result;
struct NodeOutput;

bool spatialTool(Algorithm algorithm);
QJsonObject stereoCalibration(const QByteArray& bytes);
QByteArray readStereoCalibration(const QString& path);
QJsonObject captureJson(const Document& document, const QString& project);
void restoreCapture(Document& document, const QJsonObject& json, const QString& project,
                    const std::atomic_bool* cancelled = nullptr);
Result executeSpatial(const Document& document, const NodeOutput* input = nullptr,
                      const NodeOutput* region = nullptr);
QByteArray encodeSpatial(const std::shared_ptr<const SpatialData>& data);
std::shared_ptr<const SpatialData> decodeSpatial(const QByteArray& bytes);

}  // namespace workbench
