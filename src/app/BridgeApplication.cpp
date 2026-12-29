/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 */

#include "BridgeApplication.h"

#include <AppMain.h>

#include <app-common/zap-generated/ids/Attributes.h>
#include <app-common/zap-generated/ids/Clusters.h>
#include <app/clusters/temperature-measurement-server/CodegenIntegration.h>
#include <app/reporting/reporting.h>
#include <lib/support/CHIPMem.h>
#include <lib/support/CodeUtils.h>
#include <lib/support/logging/CHIPLogging.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/PlatformManager.h>

#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdio>
#include <utility>
#include <variant>

#include "HostBridge.h"
#include "bridge/BridgeEndpointManager.h"
#include "bridge/BridgedAttributeAccess.h"
#include "bridge/StableId.h"

using namespace chip;
using namespace chip::app;
using namespace chip::app::Clusters;
using chip::Protocols::InteractionModel::Status;

namespace dxh::app {

namespace {

constexpr int kConsolePollMs = 100;

bool ConsoleHasPendingInput()
{
    int bytesWaiting = 0;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    if (ioctl(STDIN_FILENO, FIONREAD, &bytesWaiting) != 0)
    {
        return false;
    }
    return bytesWaiting > 0;
}

} // namespace

BridgeApplication & BridgeApplication::Instance()
{
    static BridgeApplication instance;
    return instance;
}

void BridgeApplication::Init()
{
    ChipLogProgress(AppServer, "DUWI Matter bridge initializing");

    bridge::BridgeEndpointManager::Instance().Initialize();

    // v2 composition root, first phase: when the host configuration
    // (HostConfig via LoadDefaultHostConfig) and the application configuration
    // (AppConfig at $DXH_APP_CONFIG, ./config/appconfig.yaml or
    // /etc/hostconfig/appconfig.yaml) are both
    // loadable, use the real HostRuntime + MatterRuntime path.  Otherwise keep
    // the legacy MockDeviceAdapter path below.
    mHostBridge = HostBridge::CreateFromEnvironment();
    if (mHostBridge != nullptr)
    {
        // MatterRuntime::Initialize() installs its own OnOff/WindowCovering
        // write handlers, so the BridgeApplication::HandleMatter* handlers
        // below must NOT be installed on the real path (no double registration).
        bridge::MatterRuntime::Instance().Initialize();
        if (mHostBridge->Start())
        {
            ChipLogProgress(AppServer,
                            "DUWI Matter bridge ready (HostRuntime path): the host worker applies the persisted "
                            "endpoint publications and the host snapshot on the Matter thread");
        }
        else
        {
            ChipLogError(AppServer, "HostRuntime path could not start; staying on the real path (no mock fallback)");
        }
        return;
    }

    bridge::SetOnOffWriteHandler(&BridgeApplication::HandleMatterOnOffWrite);
    bridge::BridgedWindowCovering::SetCommandHandlers(&BridgeApplication::HandleMatterWindowCoveringMovement,
                                                      &BridgeApplication::HandleMatterWindowCoveringStop);

    mAdapter = std::make_unique<adapters::MockDeviceAdapter>();
    mAdapter->SetStateChangedCallback(
        [](const model::DeviceDescriptor & descriptor) { BridgeApplication::Instance().OnAdapterStateChanged(descriptor); });

    if (!mAdapter->Start())
    {
        ChipLogError(AppServer, "Device adapter \"%s\" failed to start", mAdapter->Name());
        return;
    }

    AddDiscoveredDevices();
    StartConsoleThread();

    ChipLogProgress(AppServer, "DUWI Matter bridge ready. Console: c=toggle lights, t=+1C, u=sensor offline, v=sensor online");
}

void BridgeApplication::Shutdown()
{
    ChipLogProgress(AppServer, "DUWI Matter bridge shutting down");

    if (mHostBridge != nullptr)
    {
        // Real path stop order: HostBridge::Stop() stops the publication
        // timer, joins the host worker (HostRuntime::Stop) and clears the
        // command sink; MatterRuntime::Shutdown() removes the endpoints and
        // clears its Matter write handlers.
        mHostBridge->Stop();
        bridge::MatterRuntime::Instance().Shutdown();

        // Endpoint retirements recorded while MatterRuntime tears its
        // endpoints down are not device retirements: HostRuntime is already
        // stopped, so drop them instead of replaying them at the next start.
        (void) bridge::BridgeEndpointManager::Instance().TakePendingEndpointPublicationChanges();
        mHostBridge.reset();
        ChipLogProgress(AppServer, "DUWI Matter bridge stopped (HostRuntime path)");
        return;
    }

    StopConsoleThread();
    bridge::SetOnOffWriteHandler(nullptr);
    bridge::BridgedWindowCovering::SetCommandHandlers(nullptr, nullptr);

    if (mAdapter != nullptr)
    {
        mAdapter->Stop();
    }

    for (auto it = mDevices.rbegin(); it != mDevices.rend(); ++it)
    {
        bridge::BridgeEndpointManager::Instance().RemoveDevice(it->get());
    }
    mDevices.clear();
    mDevicesByPhysicalId.clear();
    mAdapter.reset();
}

void BridgeApplication::AddDiscoveredDevices()
{
    const std::vector<model::DeviceDescriptor> descriptors = mAdapter->Discover();
    ChipLogProgress(AppServer, "Adapter \"%s\" discovered %zu device(s)", mAdapter->Name(), descriptors.size());

    for (const auto & descriptor : descriptors)
    {
        auto device    = CreateDevice(descriptor);
        const int slot = bridge::BridgeEndpointManager::Instance().AddDevice(device.get());
        if (slot < 0)
        {
            ChipLogError(AppServer, "Skipping device \"%s\": could not add a dynamic endpoint (reason=%s)",
                         descriptor.physicalId.c_str(),
                         bridge::BridgeEndpointManager::AddDeviceErrorName(
                             bridge::BridgeEndpointManager::Instance().GetLastAddError()));
            continue;
        }

        // The cluster only exists after the endpoint has been created, so the
        // measured range and initial value are pushed once AddDevice() has
        // succeeded. Setting them explicitly keeps the code-driven cluster in
        // sync with the adapter snapshot (the external attribute callback is
        // not consulted for code-driven cluster reads).
        if (model::KindOf(descriptor.state) == model::DeviceKind::kTemperatureSensor)
        {
            auto & sensor = static_cast<bridge::BridgedTemperatureSensor &>(*device);
            LogErrorOnFailure(TemperatureMeasurement::SetMeasuredValueRange(sensor.GetEndpointId(), sensor.GetMinMeasuredValue(),
                                                                            sensor.GetMaxMeasuredValue()));
            LogErrorOnFailure(TemperatureMeasurement::SetMeasuredValue(sensor.GetEndpointId(), sensor.GetMeasuredValue()));
        }

        mDevicesByPhysicalId.emplace(device->GetPhysicalId(), device.get());
        mDevices.push_back(std::move(device));
    }
}

std::unique_ptr<bridge::BridgedDevice> BridgeApplication::CreateDevice(const model::DeviceDescriptor & descriptor)
{
    const std::string uniqueId = bridge::MakeStableUniqueId(mAdapter->Name(), descriptor.physicalId);

    if (model::KindOf(descriptor.state) == model::DeviceKind::kTemperatureSensor)
    {
        auto device = std::make_unique<bridge::BridgedTemperatureSensor>(descriptor, uniqueId);
        device->SetChangedCallback([](bridge::BridgedTemperatureSensor & sensor) {
            // TemperatureMeasurement is a code-driven cluster in the SDK, so
            // reads and reports are served from the cluster's own state rather
            // than from the external attribute callback. Updating it through
            // SetMeasuredValue() also triggers the attribute change report.
            LogErrorOnFailure(TemperatureMeasurement::SetMeasuredValue(sensor.GetEndpointId(), sensor.GetMeasuredValue()));
        });
        return device;
    }

    if (model::KindOf(descriptor.state) == model::DeviceKind::kWindowCovering)
    {
        auto device = std::make_unique<bridge::BridgedWindowCovering>(descriptor, uniqueId);
        device->SetChangedCallback([](bridge::BridgedWindowCovering & windowCovering) { windowCovering.PublishState(); });
        return device;
    }

    auto device = std::make_unique<bridge::BridgedOnOffDevice>(descriptor, uniqueId);
    device->SetChangedCallback([](bridge::BridgedOnOffDevice & light) {
        MatterReportingAttributeChangeCallback(light.GetEndpointId(), OnOff::Id, OnOff::Attributes::OnOff::Id);
    });
    return device;
}

void BridgeApplication::OnAdapterStateChanged(const model::DeviceDescriptor & descriptor)
{
    auto * copy = Platform::New<model::DeviceDescriptor>(descriptor);
    VerifyOrReturn(copy != nullptr, ChipLogError(AppServer, "Out of memory while applying adapter update"));

    const CHIP_ERROR err =
        DeviceLayer::PlatformMgr().ScheduleWork(&BridgeApplication::ApplyAdapterUpdate, reinterpret_cast<intptr_t>(copy));
    if (err != CHIP_NO_ERROR)
    {
        Platform::Delete(copy);
        LogErrorOnFailure(err);
    }
}

void BridgeApplication::ApplyAdapterUpdate(intptr_t context)
{
    auto * descriptor = reinterpret_cast<model::DeviceDescriptor *>(context);
    auto & app        = BridgeApplication::Instance();

    const auto it = app.mDevicesByPhysicalId.find(descriptor->physicalId);
    if (it == app.mDevicesByPhysicalId.end())
    {
        ChipLogError(AppServer, "Adapter update for unknown device \"%s\"", descriptor->physicalId.c_str());
        Platform::Delete(descriptor);
        return;
    }

    bridge::BridgedDevice * device = it->second;
    device->SetReachable(descriptor->reachable);

    switch (device->GetKind())
    {
    case model::DeviceKind::kOnOffLight: {
        const auto & state = std::get<model::OnOffLightState>(descriptor->state);
        static_cast<bridge::BridgedOnOffDevice *>(device)->ApplyOnOff(state.onOff);
        break;
    }
    case model::DeviceKind::kTemperatureSensor: {
        const auto & state = std::get<model::TemperatureSensorState>(descriptor->state);
        static_cast<bridge::BridgedTemperatureSensor *>(device)->ApplyMeasuredValue(state.measuredValue);
        break;
    }
    case model::DeviceKind::kWindowCovering: {
        const auto & state = std::get<model::WindowCoveringState>(descriptor->state);
        static_cast<bridge::BridgedWindowCovering *>(device)->ApplyPosition(state.liftPercent100ths, state.targetLiftPercent100ths,
                                                                            0, 0, state.motion);
        break;
    }
    default:
        // The mock adapter only produces the three legacy descriptors; other
        // kinds are produced exclusively by the HostRuntime/MatterRuntime path.
        break;
    }

    Platform::Delete(descriptor);
}

Status BridgeApplication::HandleMatterOnOffWrite(bridge::BridgedDevice & device, bool on)
{
    auto & app = BridgeApplication::Instance();
    if (app.mAdapter == nullptr)
    {
        return Status::Failure;
    }

    const model::AdapterStatus result = app.mAdapter->SetOnOff(device.GetPhysicalId(), on);
    if (result != model::AdapterStatus::kOk)
    {
        ChipLogError(AppServer, "Adapter rejected OnOff=%d for \"%s\" (status %u)", on ? 1 : 0, device.GetPhysicalId().c_str(),
                     static_cast<unsigned>(result));
        return Status::Failure;
    }
    return Status::Success;
}

Status BridgeApplication::HandleMatterWindowCoveringMovement(bridge::BridgedWindowCovering & device, bool tilt)
{
    auto & app = BridgeApplication::Instance();
    if (app.mAdapter == nullptr)
    {
        return Status::Failure;
    }
    if (tilt)
    {
        // The mock devices do not have a tilt-capable WindowCovering.
        return Status::Failure;
    }

    const uint16_t target             = device.GetTargetPositionLiftPercent100ths();
    const model::AdapterStatus result = app.mAdapter->SetWindowCoveringPosition(device.GetPhysicalId(), target);
    if (result != model::AdapterStatus::kOk)
    {
        ChipLogError(AppServer, "Adapter rejected window covering target=%u for \"%s\" (status %u)", target,
                     device.GetPhysicalId().c_str(), static_cast<unsigned>(result));
        return Status::Failure;
    }
    return Status::Success;
}

Status BridgeApplication::HandleMatterWindowCoveringStop(bridge::BridgedWindowCovering & device)
{
    auto & app = BridgeApplication::Instance();
    if (app.mAdapter == nullptr)
    {
        return Status::Failure;
    }

    const model::AdapterStatus result = app.mAdapter->StopWindowCovering(device.GetPhysicalId());
    if (result != model::AdapterStatus::kOk)
    {
        ChipLogError(AppServer, "Adapter rejected window covering stop for \"%s\" (status %u)", device.GetPhysicalId().c_str(),
                     static_cast<unsigned>(result));
        return Status::Failure;
    }
    return Status::Success;
}

void BridgeApplication::StartConsoleThread()
{
    mConsoleRunning.store(true);
    const int result = pthread_create(
        &mConsoleThread, nullptr,
        [](void *) -> void * {
            BridgeApplication::Instance().ConsoleLoop();
            return nullptr;
        },
        nullptr);

    if (result != 0)
    {
        mConsoleRunning.store(false);
        ChipLogError(AppServer, "Failed to start console thread (%d); console simulation disabled", result);
        return;
    }
    mConsoleThreadStarted = true;
}

void BridgeApplication::StopConsoleThread()
{
    mConsoleRunning.store(false);
    if (!mConsoleThreadStarted)
    {
        return;
    }
    pthread_join(mConsoleThread, nullptr);
    mConsoleThreadStarted = false;
}

void BridgeApplication::ConsoleLoop()
{
    while (mConsoleRunning.load())
    {
        if (!ConsoleHasPendingInput())
        {
            usleep(static_cast<useconds_t>(kConsolePollMs) * 1000);
            continue;
        }

        const int ch = getchar();
        if (ch == EOF)
        {
            break;
        }

        // Device state must be touched on the Matter thread.
        DeviceLayer::SystemLayer().ScheduleLambda([ch]() { BridgeApplication::Instance().HandleConsoleInput(ch); });
    }
}

void BridgeApplication::HandleConsoleInput(int ch)
{
    if (mAdapter == nullptr)
    {
        return;
    }

    switch (ch)
    {
    case 'c':
        mAdapter->SimulateToggleAll();
        break;
    case 't':
        mAdapter->SimulateTemperatureDelta(100);
        break;
    case 'u':
        mAdapter->SimulateFirstTemperatureSensorReachability(false);
        break;
    case 'v':
        mAdapter->SimulateFirstTemperatureSensorReachability(true);
        break;
    default:
        ChipLogProgress(AppServer, "Unknown console command '%c'", static_cast<char>(ch));
        break;
    }
}

} // namespace dxh::app

// ---------------------------------------------------------------------------
// Hooks required by examples/platform/linux:app-main.

void ApplicationInit()
{
    dxh::app::BridgeApplication::Instance().Init();
}

void ApplicationShutdown()
{
    dxh::app::BridgeApplication::Instance().Shutdown();
}
