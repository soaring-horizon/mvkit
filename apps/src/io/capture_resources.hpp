// Copyright 2026 MVKit contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "model/document.hpp"

namespace workbench {

void publishCaptureDirectory(const QString& source, const QString& destination);
void validateStereoCapture(const Document& document, const QByteArray& calibration);

}  // namespace workbench
