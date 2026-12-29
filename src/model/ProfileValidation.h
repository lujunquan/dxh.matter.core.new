/*
 *    Copyright (c) 2026 DUWI Matter Bridge Authors
 *    SPDX-License-Identifier: Apache-2.0
 *
 * Publish-time state eligibility. The HostRuntime must provide at least the
 * non-nullable mandatory state value of a profile before an endpoint is
 * exposed. Nullable measurement fields may be absent. Present values must
 * also be within their canonical range.
 */

#pragma once

#include "model/EntityTypes.h"

namespace dxh::model {

enum class StateValidationCode : uint8_t
{
    kOk = 0,
    kUnknownProfile,
    kMissingRequiredState,
    kOutOfRange,
};

struct StateValidationResult
{
    StateValidationCode code = StateValidationCode::kOk;
    const char * reason = nullptr;

    bool ok() const { return code == StateValidationCode::kOk; }
};

StateValidationResult ValidateState(ProfileId profile, const EntityState & state);
bool IsStatePublishable(ProfileId profile, const EntityState & state);

} // namespace dxh::model
