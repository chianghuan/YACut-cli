// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "napi_common.hpp"

#include <ace/xcomponent/native_interface_xcomponent.h>

#include <cstdint>
#include <string>
#include <vector>

namespace yacut::ohos_napi {

namespace {

std::string get_xcomponent_id(OH_NativeXComponent* component) {
  if (component == nullptr) {
    return {};
  }
  char id_buf[OH_XCOMPONENT_ID_LEN_MAX + 1] = {0};
  std::uint64_t id_len = OH_XCOMPONENT_ID_LEN_MAX + 1;
  if (OH_NativeXComponent_GetXComponentId(component, id_buf, &id_len) !=
      OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
    return {};
  }
  return std::string(id_buf);
}

void query_xcomponent_size(OH_NativeXComponent* component, void* window, std::uint32_t& out_w,
                           std::uint32_t& out_h) {
  std::uint64_t w = 0;
  std::uint64_t h = 0;
  if (component != nullptr && window != nullptr &&
      OH_NativeXComponent_GetXComponentSize(component, window, &w, &h) ==
          OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
    out_w = static_cast<std::uint32_t>(w);
    out_h = static_cast<std::uint32_t>(h);
  }
}

void on_surface_created_cb(OH_NativeXComponent* component, void* window) {
  const std::string id = get_xcomponent_id(component);
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  query_xcomponent_size(component, window, width, height);
  xcomponent_on_surface_created(id, static_cast<OHNativeWindow*>(window), width, height);
}

void on_surface_changed_cb(OH_NativeXComponent* component, void* window) {
  const std::string id = get_xcomponent_id(component);
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  query_xcomponent_size(component, window, width, height);
  xcomponent_on_surface_changed(id, static_cast<OHNativeWindow*>(window), width, height);
}

void on_surface_destroyed_cb(OH_NativeXComponent* component, void* /*window*/) {
  const std::string id = get_xcomponent_id(component);
  xcomponent_on_surface_destroyed(id);
}

void dispatch_touch_event_cb(OH_NativeXComponent* /*component*/, void* /*window*/) {
  // Touch interactions (hitTest / scrub) are handled on the ArkTS side via YACutEditor.hitTest().
}

OH_NativeXComponent_Callback g_xcomponent_callback{
    &on_surface_created_cb,
    &on_surface_changed_cb,
    &on_surface_destroyed_cb,
    &dispatch_touch_event_cb,
};

void try_register_xcomponent(napi_env env, napi_value exports) {
  if (env == nullptr || exports == nullptr) {
    return;
  }
  bool has_xc = false;
  if (napi_has_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &has_xc) != napi_ok ||
      !has_xc) {
    return;
  }
  napi_value export_instance = nullptr;
  if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &export_instance) !=
          napi_ok ||
      export_instance == nullptr) {
    return;
  }
  OH_NativeXComponent* native_xcomponent = nullptr;
  if (napi_unwrap(env, export_instance, reinterpret_cast<void**>(&native_xcomponent)) != napi_ok ||
      native_xcomponent == nullptr) {
    return;
  }
  const std::int32_t ret =
      OH_NativeXComponent_RegisterCallback(native_xcomponent, &g_xcomponent_callback);
  if (ret != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
    YACUT_OHOS_LOGE("OH_NativeXComponent_RegisterCallback failed: %{public}d", ret);
  }
}

napi_value init_module(napi_env env, napi_value exports) {
  std::vector<napi_property_descriptor> props;
  props.reserve(80);
  register_editor_exports(props);
  register_cli_exports(props);

  if (!props.empty()) {
    napi_define_properties(env, exports, props.size(), props.data());
  }
  try_register_xcomponent(env, exports);
  return exports;
}

napi_module g_yacut_napi_module = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = init_module,
    .nm_modname = "yacut_napi",
    .nm_priv = nullptr,
    .reserved = {nullptr},
};

}  // namespace

}  // namespace yacut::ohos_napi

extern "C" __attribute__((constructor)) void RegisterEntryModule(void) {
  napi_module_register(&yacut::ohos_napi::g_yacut_napi_module);
}
