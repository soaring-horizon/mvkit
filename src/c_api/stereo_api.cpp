#include <mvkit/c/mv_stereo.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include <reconstruction/stereo/binocular_map.hpp>
#include <reconstruction/stereo/classic_disparity.hpp>
#include <reconstruction/stereo/disparity_protocol.hpp>
#include <reconstruction/stereo/rectified_points.hpp>
#include <reconstruction/stereo/rectified_xyz.hpp>

#include "control_object.hpp"
#include "control_operator_outputs.hpp"
#include "error_state.hpp"
#include "iconic_handle.hpp"
#include "stereo_model_control.hpp"
#include "tuple_input.hpp"

namespace {

std::shared_ptr<mv::c_api::StereoModelObject> stereo_model(const mv::c_api::TupleInput& input) {
  if (input.size() != 1) {
    input.fail(mv::core::ErrorCode::InvalidCardinality, -1, "exactly one stereo model required");
  }
  if (input.at(0).kind() != mv::core::ValueKind::Handle) {
    input.fail(mv::core::ErrorCode::InvalidType, 0, "stereo model handle required");
  }
  const auto handle = input.at(0).as_handle();
  if (handle.type_id() != mv::c_api::StereoModelObject::kTypeId) {
    input.fail(mv::core::ErrorCode::InvalidType, 0, "handle must refer to an actual stereo model");
  }
  return handle.as<mv::c_api::StereoModelObject>();
}

template <class F>
auto parse_rectified_input(const mv::c_api::TupleInput& input, const char* op,
                           const char* parameter, F&& f) {
  try {
    // 拥有型控制元组在解析期间保持有效，模型字段由解析结果独立持有。
    if (const auto* owned = input.owned_tuple()) {
      return f(*owned);
    }
    return f(input.materialize());
  } catch (const mv::core::Exception& e) {
    throw mv::core::Exception(e.status(), e.error_code(), op, parameter, e.parameter_index(),
                              e.message());
  }
}

}  // namespace

extern "C" ::MvStatus mv_binocular_disparity(MvObject ImageRect1, MvObject ImageRect2,
                                             MvObject* Disparity, MvObject* Score, ::MvTuple Method,
                                             ::MvTuple MaskWidth, ::MvTuple MaskHeight,
                                             ::MvTuple TextureThresh, ::MvTuple MinDisparity,
                                             ::MvTuple MaxDisparity, ::MvTuple NumLevels,
                                             ::MvTuple ScoreThresh, ::MvTuple Filter,
                                             ::MvTuple SubDisparity) {
  return mv::c_api::translate([&] {
    constexpr auto op = "mv_binocular_disparity";
    mv::c_api::require_output(Disparity, op, "Disparity");
    mv::c_api::require_output(Score, op, "Score");
    const auto x = reinterpret_cast<std::uintptr_t>(Disparity);
    const auto y = reinterpret_cast<std::uintptr_t>(Score);
    if ((x < y ? y - x : x - y) < sizeof(void*)) {
      throw mv::core::Exception(mv::core::Status::InvalidArgument,
                                mv::core::ErrorCode::InvalidValue, op, "Output", -1,
                                "output ranges must be distinct");
    }
    const mv::c_api::TupleInput method(Method, op, "Method"), width(MaskWidth, op, "MaskWidth"),
        height(MaskHeight, op, "MaskHeight"), texture(TextureThresh, op, "TextureThresh"),
        minimum(MinDisparity, op, "MinDisparity"), maximum(MaxDisparity, op, "MaxDisparity"),
        levels(NumLevels, op, "NumLevels"), threshold(ScoreThresh, op, "ScoreThresh"),
        filter(Filter, op, "Filter"), sub(SubDisparity, op, "SubDisparity");
    const auto p = mv::reconstruction::classic_disparity_parameters(
        method.materialize(), width.materialize(), height.materialize(), texture.materialize(),
        minimum.materialize(), maximum.materialize(), levels.materialize(), threshold.materialize(),
        filter.materialize(), sub.materialize());
    mv::c_api::require_iconic(ImageRect1, op, "ImageRect1");
    mv::c_api::require_iconic(ImageRect2, op, "ImageRect2");
    ImageRect1->value.require_kind(mv::core::IconicKind::Image, op);
    ImageRect2->value.require_kind(mv::core::IconicKind::Image, op);
    mv::core::IconicTuple disparities, scores;
    // HALCON 24.11.1.0 将此算子视为单图像对，忽略后续 iconic 对象。
    if (!ImageRect1->value.empty() && !ImageRect2->value.empty()) {
      auto result = mv::reconstruction::classic_binocular_disparity(
          ImageRect1->value.at(0).as_image(), ImageRect2->value.at(0).as_image(), p);
      disparities =
          mv::core::IconicTuple{mv::core::IconicValue::from_image(std::move(result.disparity))};
      scores = mv::core::IconicTuple{mv::core::IconicValue::from_image(std::move(result.score))};
    }
    auto d = mv::c_api::make_image_handle(std::move(disparities), op);
    auto s = mv::c_api::make_image_handle(std::move(scores), op);
    *Disparity = d.release();
    *Score = s.release();
  });
}

extern "C" ::MvStatus mv_binocular_disparity_ms(MvObject ImageRect1, MvObject ImageRect2,
                                                MvObject* Disparity, MvObject* Score,
                                                ::MvTuple MinDisparity, ::MvTuple MaxDisparity,
                                                ::MvTuple SurfaceSmoothing, ::MvTuple EdgeSmoothing,
                                                ::MvTuple GenParamName, ::MvTuple GenParamValue) {
  return mv::c_api::translate([&] {
    constexpr auto op = "mv_binocular_disparity_ms";
    mv::c_api::require_output(Disparity, op, "Disparity");
    mv::c_api::require_output(Score, op, "Score");
    const auto a = reinterpret_cast<std::uintptr_t>(Disparity);
    const auto b = reinterpret_cast<std::uintptr_t>(Score);
    if ((a < b ? b - a : a - b) < sizeof(MvObject)) {
      throw mv::core::Exception(mv::core::Status::InvalidArgument,
                                mv::core::ErrorCode::InvalidValue, op, "Output", -1,
                                "output ranges must be distinct");
    }
    mv::c_api::require_iconic(ImageRect1, op, "ImageRect1");
    mv::c_api::require_iconic(ImageRect2, op, "ImageRect2");
    // 任一 iconic 数组为空时 HALCON 跳过控制验证。
    mv::reconstruction::StereoDisparityImages result;
    if (ImageRect1->value.empty() || ImageRect2->value.empty()) {
      ImageRect1->value.require_kind(mv::core::IconicKind::Image, op);
      ImageRect2->value.require_kind(mv::core::IconicKind::Image, op);
    } else {
      const mv::c_api::TupleInput lo(MinDisparity, op, "MinDisparity"),
          hi(MaxDisparity, op, "MaxDisparity"), p1(SurfaceSmoothing, op, "SurfaceSmoothing"),
          p2(EdgeSmoothing, op, "EdgeSmoothing"), n(GenParamName, op, "GenParamName"),
          v(GenParamValue, op, "GenParamValue");
      result = mv::reconstruction::binocular_disparity_ms_protocol(
          ImageRect1->value, ImageRect2->value, lo.materialize(), hi.materialize(),
          p1.materialize(), p2.materialize(), n.materialize(), v.materialize());
    }
    auto disparity = mv::c_api::make_image_handle(std::move(result.disparity), op);
    auto score = mv::c_api::make_image_handle(std::move(result.score), op);
    *Disparity = disparity.release();
    *Score = score.release();
  });
}

extern "C" ::MvStatus mv_gen_binocular_rectification_map(
    MvObject* Map1, MvObject* Map2, ::MvTuple CamParam1, ::MvTuple CamParam2, ::MvTuple RelPose,
    ::MvTuple SubSampling, ::MvTuple Method, ::MvTuple MapType, MvTuple* CamParamRect1,
    MvTuple* CamParamRect2, MvTuple* CamPoseRect1, MvTuple* CamPoseRect2, MvTuple* RelPoseRect) {
  return mv::c_api::translate([&] {
    constexpr auto op = "mv_gen_binocular_rectification_map";
    const std::array<const void*, 7> outputs{
        Map1, Map2, CamParamRect1, CamParamRect2, CamPoseRect1, CamPoseRect2, RelPoseRect};
    for (std::size_t i = 0; i < outputs.size(); ++i) {
      mv::c_api::require_output(outputs[i], op);
      const auto a = reinterpret_cast<std::uintptr_t>(outputs[i]);
      for (std::size_t j = 0; j < i; ++j) {
        const auto b = reinterpret_cast<std::uintptr_t>(outputs[j]);
        if ((a < b ? b - a : a - b) < sizeof(void*)) {
          throw mv::core::Exception(mv::core::Status::InvalidArgument,
                                    mv::core::ErrorCode::InvalidValue, op, "Output",
                                    static_cast<std::int64_t>(i), "output ranges must be distinct");
        }
      }
    }
    mv::c_api::ControlOutputs<5> controls(
        op, {CamParamRect1, CamParamRect2, CamPoseRect1, CamPoseRect2, RelPoseRect});
    const mv::c_api::TupleInput a(CamParam1, op, "CamParam1"), b(CamParam2, op, "CamParam2"),
        p(RelPose, op, "RelPose"), s(SubSampling, op, "SubSampling"), m(Method, op, "Method"),
        t(MapType, op, "MapType");
    if (m.size() != 1) {
      m.fail(mv::core::ErrorCode::InvalidCardinality, -1, "exactly one method required");
    }
    if (t.size() != 1) {
      t.fail(mv::core::ErrorCode::InvalidCardinality, -1, "exactly one map type required");
    }
    auto result = mv::reconstruction::binocular_rectification_maps(
        a.materialize(), b.materialize(), p.materialize(), s.scalar_number(), m.string(0),
        t.string(0));
    auto map1 = mv::c_api::make_image_handle(std::move(result.maps[0]));
    auto map2 = mv::c_api::make_image_handle(std::move(result.maps[1]));
    controls[0] = std::move(result.cameras[0]);
    controls[1] = std::move(result.cameras[1]);
    controls[2] = std::move(result.camera_poses[0]);
    controls[3] = std::move(result.camera_poses[1]);
    controls[4] = std::move(result.relative_pose);
    *Map1 = map1.release();
    *Map2 = map2.release();
    controls.Commit();
  });
}

extern "C" ::MvStatus mv_disparity_to_point_3d(::MvTuple CamParamRect1, ::MvTuple CamParamRect2,
                                               ::MvTuple RelPoseRect, ::MvTuple Row1,
                                               ::MvTuple Col1, ::MvTuple Disparity, ::MvTuple* X,
                                               ::MvTuple* Y, ::MvTuple* Z) {
  return mv::c_api::translate([&] {
    constexpr auto op = "mv_disparity_to_point_3d";
    mv::c_api::ControlOutputs<3> output(op, {X, Y, Z});
    const mv::c_api::TupleInput a(CamParamRect1, op, "CamParamRect1"),
        b(CamParamRect2, op, "CamParamRect2"), p(RelPoseRect, op, "RelPoseRect"),
        r(Row1, op, "Row1"), c(Col1, op, "Col1"), d(Disparity, op, "Disparity");
    auto ca =
        parse_rectified_input(a, op, "CamParamRect1", mv::reconstruction::parse_rectified_camera);
    auto cb =
        parse_rectified_input(b, op, "CamParamRect2", mv::reconstruction::parse_rectified_camera);
    bool nonfinite_rotation = false;
    auto pose = parse_rectified_input(p, op, "RelPoseRect", [&](const mv::core::Tuple& v) {
      return mv::reconstruction::parse_rectified_pose(v, &nonfinite_rotation);
    });
    if (!r.size()) {
      r.fail(mv::core::ErrorCode::InvalidCardinality, -1, "nonempty coordinate tuple required");
    }
    if (c.size() != r.size()) {
      c.fail(mv::core::ErrorCode::InvalidCardinality, -1, "coordinate tuple lengths must match");
    }
    if (d.size() != r.size()) {
      d.fail(mv::core::ErrorCode::InvalidCardinality, -1, "coordinate tuple lengths must match");
    }
    for (std::size_t i = 0; i < r.size(); ++i) {
      const auto row = r.number(i);
      const auto col = c.number(i);
      const auto disparity = d.number(i);
      mv::Point3d point;
      try {
        point = mv::reconstruction::rectified_disparity_point(ca, cb, pose, nonfinite_rotation, row,
                                                              col, disparity);
      } catch (const mv::core::Exception& e) {
        throw mv::core::Exception(e.status(), e.error_code(), op, "Disparity",
                                  static_cast<std::int64_t>(i), e.message());
      }
      output[0].append(point.x);
      output[1].append(point.y);
      output[2].append(point.z);
    }
    output.Commit();
  });
}

extern "C" ::MvStatus mv_disparity_image_to_xyz(::MvObject Disparity, ::MvObject* X, ::MvObject* Y,
                                                ::MvObject* Z, ::MvTuple CamParamRect1,
                                                ::MvTuple CamParamRect2, ::MvTuple RelPoseRect) {
  return mv::c_api::translate([&] {
    constexpr auto op = "mv_disparity_image_to_xyz";
    for (auto p : {X, Y, Z}) {
      mv::c_api::require_output(p, op);
    }
    if (X == Y || X == Z || Y == Z) {
      throw mv::core::Exception(mv::core::Status::InvalidArgument,
                                mv::core::ErrorCode::InvalidValue, op, "Output", -1,
                                "output pointers must be distinct");
    }
    mv::c_api::require_iconic(Disparity, op, "Disparity");
    Disparity->value.require_kind(mv::core::IconicKind::Image, op);
    const mv::c_api::TupleInput first(CamParamRect1, op, "CamParamRect1"),
        second(CamParamRect2, op, "CamParamRect2"), relative(RelPoseRect, op, "RelPoseRect");
    std::vector<mv::core::Image> xs, ys, zs;
    if (!Disparity->value.empty()) {
      mv::reconstruction::RectifiedXyzGeometry geometry;
      geometry.first = parse_rectified_input(first, op, "CamParamRect1",
                                             mv::reconstruction::parse_rectified_camera);
      geometry.second = parse_rectified_input(second, op, "CamParamRect2",
                                              mv::reconstruction::parse_rectified_camera);
      geometry.pose =
          parse_rectified_input(relative, op, "RelPoseRect", [&](const mv::core::Tuple& t) {
            return mv::reconstruction::parse_rectified_pose(t, &geometry.nonfinite_rotation);
          });
      const auto t = geometry.pose.translation;
      geometry.baseline = std::sqrt(t.x * t.x + t.y * t.y + t.z * t.z);
      try {
        mv::reconstruction::validate_rectified_xyz_geometry(geometry);
      } catch (const mv::core::Exception& e) {
        throw mv::core::Exception(e.status(), e.error_code(), op, e.parameter(),
                                  e.parameter_index(), e.message());
      }
      xs.reserve(Disparity->value.size());
      ys.reserve(Disparity->value.size());
      zs.reserve(Disparity->value.size());
      for (std::size_t i = 0; i < Disparity->value.size(); ++i) {
        try {
          auto images = mv::reconstruction::rectified_disparity_xyz(
              Disparity->value.at(i).as_image(), geometry);
          xs.push_back(std::move(images.x));
          ys.push_back(std::move(images.y));
          zs.push_back(std::move(images.z));
        } catch (const mv::core::Exception& e) {
          throw mv::core::Exception(e.status(), e.error_code(), op, "Disparity",
                                    static_cast<std::int64_t>(i), e.message());
        }
      }
    }
    auto x = mv::c_api::make_image_handle(mv::core::make_image_tuple(std::move(xs)), op);
    auto y = mv::c_api::make_image_handle(mv::core::make_image_tuple(std::move(ys)), op);
    auto z = mv::c_api::make_image_handle(mv::core::make_image_tuple(std::move(zs)), op);
    *X = x.release();
    *Y = y.release();
    *Z = z.release();
  });
}

extern "C" ::MvStatus mv_create_stereo_model(::MvTuple CameraSetupModelID, ::MvTuple Method,
                                             ::MvTuple GenParamName, ::MvTuple GenParamValue,
                                             ::MvTuple* StereoModelID) {
  return mv::c_api::translate([&] {
    constexpr auto op = "mv_create_stereo_model";
    mv::c_api::ControlOutputs<1> out(op, {StereoModelID});
    const mv::c_api::TupleInput setup(CameraSetupModelID, op, "CameraSetupModelID"),
        method(Method, op, "Method"), names(GenParamName, op, "GenParamName"),
        values(GenParamValue, op, "GenParamValue");
    if (setup.size() != 1) {
      setup.fail(mv::core::ErrorCode::InvalidCardinality, -1, "exactly one camera setup required");
    }
    if (method.size() != 1) {
      method.fail(mv::core::ErrorCode::InvalidCardinality, -1, "exactly one method required");
    }
    if (setup.at(0).kind() != mv::core::ValueKind::Handle) {
      setup.fail(mv::core::ErrorCode::InvalidType, 0, "camera setup handle required");
    }
    const auto handle = setup.at(0).as_handle();
    if (handle.type_id() != mv::c_api::CameraSetupModelObject::kTypeId) {
      setup.fail(mv::core::ErrorCode::InvalidType, 0, "camera setup model required");
    }
    const auto camera = handle.as<mv::c_api::CameraSetupModelObject>();
    if (!camera->handle()->value) {
      setup.fail(mv::core::ErrorCode::InvalidObjectState, 0, "camera setup is not initialized");
    }
    out[0].append(mv::core::Handle::make<mv::c_api::StereoModelObject>(
        *camera->handle()->value, method.string(0), names.materialize(), values.materialize()));
    out.Commit();
  });
}

extern "C" ::MvStatus mv_set_stereo_model_param(::MvTuple StereoModelID, ::MvTuple GenParamName,
                                                ::MvTuple GenParamValue) {
  return mv::c_api::translate([&] {
    constexpr auto op = "mv_set_stereo_model_param";
    const mv::c_api::TupleInput id(StereoModelID, op, "StereoModelID"),
        names(GenParamName, op, "GenParamName"), values(GenParamValue, op, "GenParamValue");
    stereo_model(id)->value.set_parameters(names.materialize(), values.materialize());
  });
}

extern "C" ::MvStatus mv_clear_stereo_model(::MvTuple StereoModelID) {
  return mv::c_api::translate([&] {
    const mv::c_api::TupleInput id(StereoModelID, "mv_clear_stereo_model", "StereoModelID");
    stereo_model(id)->clear();
  });
}

extern "C" ::MvStatus mv_reconstruct_points_stereo(::MvTuple StereoModelID, ::MvTuple Row,
                                                   ::MvTuple Column, ::MvTuple CovIP,
                                                   ::MvTuple CameraIdx, ::MvTuple PointIdx,
                                                   ::MvTuple* X, ::MvTuple* Y, ::MvTuple* Z,
                                                   ::MvTuple* CovWP, ::MvTuple* PointIdxOut) {
  return mv::c_api::translate([&] {
    constexpr auto op = "mv_reconstruct_points_stereo";
    mv::c_api::ControlOutputs<5> out(op, {X, Y, Z, CovWP, PointIdxOut});
    const mv::c_api::TupleInput id(StereoModelID, op, "StereoModelID"), rows(Row, op, "Row"),
        columns(Column, op, "Column"), cov(CovIP, op, "CovIP"), cameras(CameraIdx, op, "CameraIdx"),
        points(PointIdx, op, "PointIdx");
    auto result = stereo_model(id)->value.reconstruct(rows.materialize(), columns.materialize(),
                                                      cov.materialize(), cameras.materialize(),
                                                      points.materialize());
    out[0] = std::move(result.x);
    out[1] = std::move(result.y);
    out[2] = std::move(result.z);
    out[3] = std::move(result.covariance);
    out[4] = std::move(result.indices);
    out.Commit();
  });
}
