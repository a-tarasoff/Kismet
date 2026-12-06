// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"

struct FKismetAIAgentConfig;

// Internals of KismetAITelemetry that need to be reachable from automation
// tests without becoming part of the public plugin API. Tests in
// Private/Tests/ can #include this directly; external modules cannot, because
// the header lives in Private/.
//
// Anything declared here MUST also be defined in KismetAITelemetry.cpp.

namespace KismetAITelemetryInternal
{
	enum class ECategory : uint8 { Always, Runs, ToolCalls, Errors, Crashes };

	// Map an event.type string to the telemetry category that gates it.
	// Mirrors categoryFor() in app/api/v1/telemetry/events/route.ts —
	// keep in sync. The activation events panel_opened, provider_configured
	// and run_blocked are usage telemetry: Runs, never Always.
	ECategory CategoryForEventType(const FString& Type);

	// Profile ids that the config change from Before to After configured
	// (see KismetAITelemetry::ReportProviderConfigChange). No dedupe.
	TArray<FString> ConfiguredProviders(const FKismetAIAgentConfig& Before, const FKismetAIAgentConfig& After);

	// True the first time Key is claimed in this process. Backs the
	// once-per-editor-session activation events.
	bool ClaimOnce(const FString& Key);

	// Parametric sanitizer for diagnostic strings. Replaces:
	//   - ProjectDir prefix              -> <ProjectDir>/
	//   - HomeDir prefix                 -> <Home>/
	//   - (../)+(Users|home)/<name>      -> <Home>
	//   - /Users/<name>, /home/<name>    -> <Home>
	//   - [A-Z]:\Users\<name>            -> <Home>
	// Tests pin ProjectDir and HomeDir to known values for determinism. The
	// in-process wrapper SanitizeForTelemetry() supplies the real engine roots.
	FString SanitizeForTelemetryWithRoots(
		FString Msg,
		const FString& ProjectDir,
		const FString& HomeDir);
}
