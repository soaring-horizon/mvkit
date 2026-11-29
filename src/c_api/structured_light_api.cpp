#include <mvkit/c/mv_structured_light.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include <core/exception.hpp>
#include <reconstruction/camera_setup.hpp>
#include <reconstruction/object_model3d.hpp>
#include <reconstruction/structured_light/calibration.hpp>
#include <reconstruction/structured_light/decode.hpp>
#include <reconstruction/structured_light/io.hpp>
#include <reconstruction/structured_light/pattern.hpp>
#include <reconstruction/structured_light/reconstruct.hpp>

#include "control_object.hpp"
#include "control_operator_outputs.hpp"
#include "error_state.hpp"
#include "iconic_handle.hpp"
#include "opaque.hpp"
#include "structured_error.hpp"
#include "tuple_input.hpp"

namespace {

using mv::c_api::Exception;
using mv::c_api::TupleInput;
using mv::core::Status;

void require_output(const void* output, const char* operation) {
  if (!output) {
    throw Exception(Status::InvalidArgument, operation, "output pointer must not be null");
  }
}

const mv::core::IconicTuple& image_objects(::MvObject handle, const char* operation) {
  if (!handle) {
    throw Exception(Status::InvalidArgument, operation, "image handle must not be null");
  }
  handle->value.require_kind(mv::core::IconicKind::Image, operation);
  return handle->value;
}

mv::reconstruction::StructuredLightModel& structured_model(::MvStructuredLightModel handle,
                                                           const char* operation) {
  if (!handle || !handle->value) {
    throw Exception(Status::InvalidArgument, operation, "structured-light model must not be null");
  }
  return *handle->value;
}

void append_object_model(mv::core::Tuple* result, mv::reconstruction::ObjectModel3DData value) {
  auto handle = std::make_unique<MvObjectModel3DImpl>();
  handle->value = std::move(value);
  result->append(mv::core::Handle::make<mv::c_api::ObjectModel3DObject>(handle.get()));
  mv::c_api::release_opaque(handle.release());
}

void append_camera_setup(mv::core::Tuple* result, mv::reconstruction::CameraSetupModel value) {
  auto handle = std::make_unique<MvCameraSetupModelImpl>();
  handle->value = std::make_unique<mv::reconstruction::CameraSetupModel>(std::move(value));
  result->append(mv::core::Handle::make<mv::c_api::CameraSetupModelObject>(handle.get()));
  mv::c_api::release_opaque(handle.release());
}

void append_structured_model(mv::core::Tuple* result,
                             mv::reconstruction::StructuredLightModel value) {
  auto handle = std::make_unique<MvStructuredLightModelImpl>();
  handle->value = std::make_unique<mv::reconstruction::StructuredLightModel>(std::move(value));
  result->append(mv::core::Handle::make<mv::c_api::StructuredLightModelObject>(handle.get()));
  mv::c_api::release_opaque(handle.release());
}

::MvStringView light_text(::MvTuple input, const char* op, const char* parameter) {
  TupleInput value(input, op, parameter);
  if (value.size() != 1) {
    value.fail(mv::core::ErrorCode::InvalidCardinality, -1, "exactly one string required");
  }
  auto text = value.string(0);
  return {text.data(), text.size()};
}

MvStructuredLightModelImpl& light_model(::MvTuple input, const char* op) {
  TupleInput value(input, op, "StructuredLightModel");
  if (value.size() != 1) {
    value.fail(mv::core::ErrorCode::InvalidCardinality, -1,
               "exactly one structured-light model required");
  }
  try {
    auto wrapper = value.at(0).as_handle().as<mv::c_api::StructuredLightModelObject>();
    auto* model = wrapper->handle();
    (void)structured_model(model, op);
    return *model;
  } catch (const mv::core::Exception& e) {
    throw Exception(e.status(), e.error_code(), op, "StructuredLightModel", 0, e.message());
  }
}

std::filesystem::path light_path(::MvTuple input, const char* op) {
  auto text = light_text(input, op, "FileName");
  std::string_view value(text.data, text.size);
  if (value.find('\0') != std::string_view::npos) {
    throw Exception(Status::InvalidArgument, op, "path must be UTF-8 without embedded NUL");
  }
  if (value.empty()) {
    return std::filesystem::path{".mvslm"};
  }
  return std::filesystem::u8path(value.begin(), value.end());
}

}  // namespace

extern "C" ::MvStatus mv_create_structured_light_model(::MvTuple ModelType,
                                                       ::MvTuple* StructuredLightModel) {
  return mv::c_api::translate([&] {
    const char* op = "mv_create_structured_light_model";
    mv::c_api::ControlOutputs<1> out(op, {StructuredLightModel});
    auto type = light_text(ModelType, op, "ModelType");
    append_structured_model(
        &out[0], mv::reconstruction::create_structured_light_model({type.data, type.size}));
    out.Commit();
  });
}

extern "C" ::MvStatus mv_write_structured_light_model(::MvTuple StructuredLightModel,
                                                      ::MvTuple FileName) {
  return mv::c_api::translate([&] {
    const char* op = "mv_write_structured_light_model";
    auto& model = light_model(StructuredLightModel, op);
    mv::reconstruction::write_structured_light_model(light_path(FileName, op), *model.value);
  });
}

extern "C" ::MvStatus mv_read_structured_light_model(::MvTuple FileName,
                                                     ::MvTuple* StructuredLightModel) {
  return mv::c_api::translate([&] {
    const char* op = "mv_read_structured_light_model";
    mv::c_api::ControlOutputs<1> out(op, {StructuredLightModel});
    append_structured_model(
        &out[0], mv::reconstruction::read_structured_light_model(light_path(FileName, op)));
    out.Commit();
  });
}

extern "C" ::MvStatus mv_set_structured_light_model_param(::MvTuple StructuredLightModel,
                                                          ::MvTuple GenParamName,
                                                          ::MvTuple GenParamValue) {
  return mv::c_api::translate([&] {
    const char* op = "mv_set_structured_light_model_param";
    auto& model = light_model(StructuredLightModel, op);
    TupleInput names(GenParamName, op, "GenParamName"), values(GenParamValue, op, "GenParamValue");
    if (!names.size()) {
      names.fail(mv::core::ErrorCode::InvalidCardinality, -1, "parameter names must not be empty");
    }
    if (names.size() != values.size()) {
      values.fail(mv::core::ErrorCode::InvalidCardinality, -1,
                  "parameter columns must have equal lengths");
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
      (void)names.string(i);
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
      const auto key = names.string(i);
      if (key == "camera_setup_model") {
        const auto value = values.at(i);
        if (value.kind() == mv::core::ValueKind::Int64 && value.as_int64() == 0) {
          model.value->set_camera_setup(std::nullopt);
        } else {
          if (value.kind() != mv::core::ValueKind::Handle) {
            values.fail(mv::core::ErrorCode::InvalidType, static_cast<std::int64_t>(i),
                        "camera setup handle required");
          }
          try {
            const auto owner = value.as_handle().as<mv::c_api::CameraSetupModelObject>();
            if (!owner->handle()->valid.load() || !owner->handle()->value) {
              values.fail(mv::core::ErrorCode::InvalidObjectState, static_cast<std::int64_t>(i),
                          "camera setup is cleared");
            }
            model.value->set_camera_setup(*owner->handle()->value);
          } catch (const mv::core::Exception& error) {
            throw mv::core::Exception(error.status(), error.error_code(), op, "GenParamValue",
                                      static_cast<std::int64_t>(i), error.message());
          }
        }
        continue;
      }
      if (key == "pattern_width" || key == "pattern_height" || key == "min_stripe_width" ||
          key == "single_stripe_width" || key == "min_gray_difference") {
        (void)values.integer(i);
      }
      if (key == "persistence" && values.at(i).kind() == mv::core::ValueKind::Real64) {
        values.fail(mv::core::ErrorCode::InvalidType, static_cast<std::int64_t>(i),
                    "persistence requires string or integer");
      }
      mv::core::Tuple single;
      single.append(values.at(i));
      // 每次内核更新独立提供强异常保证；HALCON 保留此前成功更新。
      mv::reconstruction::set_structured_light_model_param(*model.value, names.string(i), single);
    }
  });
}

extern "C" ::MvStatus mv_get_structured_light_model_param(::MvTuple StructuredLightModel,
                                                          ::MvTuple GenParamName,
                                                          ::MvTuple* GenParamValue) {
  return mv::c_api::translate([&] {
    const char* op = "mv_get_structured_light_model_param";
    mv::c_api::ControlOutputs<1> out(op, {GenParamValue});
    auto& model = light_model(StructuredLightModel, op);
    TupleInput names(GenParamName, op, "GenParamName");
    if (!names.size()) {
      names.fail(mv::core::ErrorCode::InvalidCardinality, -1, "query must not be empty");
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
      mv::core::Tuple part;
      if (names.string(i) == "camera_setup_model") {
        if (model.value->camera_setup()) {
          append_camera_setup(&part, *model.value->camera_setup());
        } else {
          part.append(std::int64_t{0});
        }
      } else {
        mv::reconstruction::get_structured_light_model_param(*model.value, names.string(i), &part);
      }
      out[0] = out[0].concat(part);
    }
    out.Commit();
  });
}

extern "C" ::MvStatus mv_gen_structured_light_pattern(::MvObject* PatternImages,
                                                      ::MvTuple StructuredLightModel) {
  return mv::c_api::translate([&] {
    const char* op = "mv_gen_structured_light_pattern";
    require_output(PatternImages, op);
    auto& model = light_model(StructuredLightModel, op);
    auto candidate = model.value->clone();
    auto result = mv::c_api::make_image_handle(
        mv::reconstruction::gen_structured_light_pattern(candidate), op);
    *model.value = std::move(candidate);
    *PatternImages = result.release();
  });
}

extern "C" ::MvStatus mv_decode_structured_light_pattern(::MvObject CameraImages,
                                                         ::MvTuple StructuredLightModel) {
  return mv::c_api::translate([&] {
    const char* op = "mv_decode_structured_light_pattern";
    auto& model = light_model(StructuredLightModel, op);
    auto candidate = model.value->clone();
    mv::reconstruction::decode_structured_light_pattern(image_objects(CameraImages, op), candidate);
    *model.value = std::move(candidate);
  });
}

extern "C" ::MvStatus mv_get_structured_light_object(::MvObject* Object,
                                                     ::MvTuple StructuredLightModel,
                                                     ::MvTuple ObjectName) {
  return mv::c_api::translate([&] {
    const char* op = "mv_get_structured_light_object";
    require_output(Object, op);
    auto& model = light_model(StructuredLightModel, op);
    auto key = light_text(ObjectName, op, "ObjectName");
    auto result =
        mv::reconstruction::get_structured_light_object(*model.value, {key.data, key.size});
    *Object = mv::c_api::make_iconic(std::move(result)).release();
  });
}

extern "C" ::MvStatus mv_reconstruct_surface_structured_light(::MvTuple StructuredLightModel,
                                                              ::MvTuple* ObjectModel3D) {
  return mv::c_api::translate([&] {
    const char* op = "mv_reconstruct_surface_structured_light";
    mv::c_api::ControlOutputs<1> out(op, {ObjectModel3D});
    auto& model = light_model(StructuredLightModel, op);
    append_object_model(&out[0],
                        mv::reconstruction::reconstruct_surface_structured_light(*model.value));
    out.Commit();
  });
}
