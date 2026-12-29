/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Adapter between the ember external-attribute callbacks and the bridged
 * device objects. Commands are forwarded to the application layer through a
 * function pointer so this file stays independent from the concrete adapter.
 */

#pragma once

#include <protocols/interaction_model/StatusCode.h>

#include "model/EntityTypes.h"

namespace dxh::bridge {

class BridgedDevice;
class BridgedDimmableLight;

/// Handler invoked when a Matter controller writes the OnOff attribute.
/// All device kinds that expose the OnOff cluster (on/off light, switch,
/// outlet, dimmable light, ...) use this one handler.
using OnOffWriteHandler = chip::Protocols::InteractionModel::Status (*)(BridgedDevice & device, bool on);

void SetOnOffWriteHandler(OnOffWriteHandler handler);

/// Handler invoked when a Matter controller writes LevelControl's
/// CurrentLevel (or an ember-internal LevelControl transition writes it).
/// The value is already the canonical 0..100 brightness percentage.
using BrightnessWriteHandler = chip::Protocols::InteractionModel::Status (*)(BridgedDevice & device,
                                                                              uint8_t brightnessPercent);

void SetBrightnessWriteHandler(BrightnessWriteHandler handler);

/// Handler invoked when a Matter controller writes ColorControl's
/// ColorTemperatureMireds (or an ember-internal CT transition writes it).
/// The value is the canonical colour temperature in Kelvin.
using ColorTemperatureWriteHandler = chip::Protocols::InteractionModel::Status (*)(BridgedDevice & device,
                                                                                     uint32_t colorTemperatureKelvin);

void SetColorTemperatureWriteHandler(ColorTemperatureWriteHandler handler);

/// Handler invoked when a Matter controller writes ColorControl's HS or XY
/// attributes (or an ember-internal color transition writes them) on a C-02
/// colour light.  The host's kColorLight command requires colour AND
/// brightnessPercent together, so the current mirror level is included.
using ColorWriteHandler = chip::Protocols::InteractionModel::Status (*)(BridgedDevice & device, model::HsvColor color,
                                                                         uint8_t brightnessPercent);

void SetColorWriteHandler(ColorWriteHandler handler);

/// Handler invoked when a Matter controller writes the Thermostat SystemMode
/// (or SetpointRaiseLower resolves the mode change).
using ThermostatModeWriteHandler = chip::Protocols::InteractionModel::Status (*)(BridgedDevice & device,
                                                                                 model::HvacMode hvacMode);

void SetThermostatModeWriteHandler(ThermostatModeWriteHandler handler);

/// Handler invoked when a Matter controller writes either occupied setpoint
/// (or SetpointRaiseLower computes a new one).  The canonical target is the
/// single ac_set_temp / fh_set_temp value.
using ThermostatTargetTemperatureWriteHandler =
    chip::Protocols::InteractionModel::Status (*)(BridgedDevice & device, int32_t targetTemperatureCentiC);

void SetThermostatTargetTemperatureWriteHandler(ThermostatTargetTemperatureWriteHandler handler);

/// Handler for a controller-driven FanControl state change on a ventilation
/// endpoint (C-04).  `ventilationMode` is nullopt when the fan was turned off.
using VentilationWriteHandler = chip::Protocols::InteractionModel::Status (*)(BridgedDevice & device, bool onOff,
                                                                              std::optional<model::VentilationMode> ventilationMode);

void SetVentilationWriteHandler(VentilationWriteHandler handler);

/// Used by BridgedVentilation's FanControl delegate to reach the registered
/// handler without exposing the global.
chip::Protocols::InteractionModel::Status ForwardVentilationWrite(BridgedDevice & device, bool onOff,
                                                                   std::optional<model::VentilationMode> ventilationMode);

/// Handler for a controller-driven window motion action on the LF-only
/// WindowCovering endpoints (WindowCoveringBinary / C-06 RemoteWindow).
using WindowMotionWriteHandler = chip::Protocols::InteractionModel::Status (*)(BridgedDevice & device,
                                                                               model::WindowMotion motion);

void SetWindowMotionWriteHandler(WindowMotionWriteHandler handler);

/// Used by the LF-only WindowCovering command handler to reach the registered
/// motion handler without exposing the global.
chip::Protocols::InteractionModel::Status ForwardWindowMotionWrite(BridgedDevice & device, model::WindowMotion motion);

/// Used by BridgedRemoteOnOff's custom OnOff command handler to reach the
/// registered OnOff handler (the host turns on => custom_key1).
chip::Protocols::InteractionModel::Status ForwardOnOffWrite(BridgedDevice & device, bool on);

} // namespace dxh::bridge
