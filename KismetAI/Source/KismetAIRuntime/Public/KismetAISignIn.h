// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"

class FJsonObject;

// Subscription sign-in: a provider profile whose credential is an account
// sign-in instead of a pasted key (providers.json "sign_in").
//
// The flows follow the pi coding agent's (github.com/earendil-works/pi, MIT,
// packages/ai/src/auth/oauth, read 2026-12-11): the same endpoints, client ids
// and token shapes. Each is a device authorization grant (RFC 8628) or a
// vendor variant of one; some add an exchange step after the user approves.
//
// Three layers, so the protocol is testable with no network:
//   - request builders and response parsers (pure);
//   - FKismetAISignInStore, the live credential per profile (thread-safe,
//     persisted through KismetAIKeyStore);
//   - KismetAISignIn::Begin / Refresh, which run the requests over HTTP.
//
// A signed-in credential is live state, not run configuration: a run that
// outlasts its access token must pick up the refreshed one, so
// KismetAIProviders::GetApiKey reads the store, not the run's frozen config.

enum class EKismetAISignInFlow : uint8
{
	None,
	KimiCoding,     // auth.kimi.com device grant
	Xai,            // auth.x.ai device grant (SuperGrok / X Premium)
	Meta,           // auth.meta.com device grant, then a one-day Model API key
	GitHubCopilot,  // GitHub device grant, then a short-lived Copilot token
	OpenAICodex,    // ChatGPT plan through the Codex backend
};

struct KISMETAIRUNTIME_API FKismetAISignInCredential
{
	FString Access;            // sent as the bearer token
	FString Refresh;           // what renews Access (a refresh token, or the identity token)
	int64 ExpiresAtUnix = 0;   // when Access stops working; already includes the flow's safety margin
	// Flow-specific values: "account_id" (Codex), "enterprise_domain" (Copilot).
	TMap<FString, FString> Extra;

	bool IsSet() const { return !Access.IsEmpty(); }
	bool IsExpired(int64 NowUnix) const { return ExpiresAtUnix > 0 && NowUnix >= ExpiresAtUnix; }
	// True when Access should be renewed now: it expires within MarginSeconds.
	bool NeedsRefresh(int64 NowUnix, int64 MarginSeconds) const { return ExpiresAtUnix > 0 && NowUnix + MarginSeconds >= ExpiresAtUnix; }

	FString ToJson() const;
	static bool FromJson(const FString& Json, FKismetAISignInCredential& Out);
};

// The live credential for each signed-in profile, keyed by profile id.
class KISMETAIRUNTIME_API FKismetAISignInStore
{
public:
	static FKismetAISignInStore& Get();

	bool Find(const FString& ProviderId, FKismetAISignInCredential& Out) const;
	bool Has(const FString& ProviderId) const;

	// Replace the credential. bPersist writes ~/.kismet/<id>-signin_key.enc.
	void Set(const FString& ProviderId, const FKismetAISignInCredential& Credential, bool bPersist = true);
	// Forget it, in memory and on disk. Does not revoke anything at the provider.
	void Clear(const FString& ProviderId, bool bPersist = true);

	// Read the stored credential for ProviderId into memory. False when none.
	bool LoadPersisted(const FString& ProviderId);

	// Keystore slot a profile's sign-in is stored under.
	static FString SlotFor(const FString& ProviderId);

private:
	mutable FCriticalSection Lock;
	TMap<FString, FKismetAISignInCredential> Credentials;
};

namespace KismetAISignIn
{
	// providers.json "sign_in" value <-> flow. Unknown names fail the profile load.
	KISMETAIRUNTIME_API bool ParseFlow(const FString& Name, EKismetAISignInFlow& Out);
	KISMETAIRUNTIME_API FString FlowName(EKismetAISignInFlow Flow);

	// One HTTP request of a flow, built without sending it.
	struct FRequest
	{
		FString Verb = TEXT("POST");
		FString Url;
		TMap<FString, FString> Headers;
		FString Body;
	};

	struct FOptions
	{
		// GitHub Enterprise host for Copilot ("company.ghe.com" or a URL); empty = github.com.
		FString EnterpriseDomain;
	};

	// What the user is shown after the first request.
	struct FDeviceAuthorization
	{
		FString DeviceCode;        // sent back when polling; Codex: the device_auth_id
		FString UserCode;
		FString VerificationUrl;   // opened in the browser; always http(s)
		int32 IntervalSeconds = 5; // RFC 8628 default when the server names none
		int32 ExpiresInSeconds = 900;
	};

	enum class EPollStatus : uint8 { Pending, SlowDown, Failed, Complete };

	struct FPollResult
	{
		EPollStatus Status = EPollStatus::Failed;
		FString Error;
		int32 SlowDownIntervalSeconds = 0;   // > 0 when the server named the new interval
		// Complete, and the flow has no exchange step: the finished credential.
		FKismetAISignInCredential Credential;
		// Complete, and an exchange follows: what it needs.
		FString Grant;          // Meta identity token, GitHub token, Codex authorization code
		FString CodeVerifier;   // Codex
	};

	// Host of a GitHub Enterprise domain or URL; empty when the input is blank or unusable.
	KISMETAIRUNTIME_API FString NormalizeDomain(const FString& Input);
	// A verification link is opened in the user's browser, so only http(s) passes.
	KISMETAIRUNTIME_API bool IsTrustedHttpUrl(const FString& Url);
	// The JSON payload of a JWT, or null when the token is not one.
	KISMETAIRUNTIME_API TSharedPtr<FJsonObject> DecodeJwtPayload(const FString& Token);
	// Copilot's API base, from the "proxy-ep" field of its token, else the enterprise or public default.
	KISMETAIRUNTIME_API FString CopilotBaseUrl(const FString& CopilotToken, const FString& EnterpriseDomain);

	// Step 1: ask for a device code.
	KISMETAIRUNTIME_API FRequest BuildStartRequest(EKismetAISignInFlow Flow, const FOptions& Options);
	KISMETAIRUNTIME_API bool ParseStartResponse(EKismetAISignInFlow Flow, int32 HttpCode, const FString& Body,
		FDeviceAuthorization& Out, FString& OutError);

	// Step 2: poll until the user approves.
	KISMETAIRUNTIME_API FRequest BuildPollRequest(EKismetAISignInFlow Flow, const FOptions& Options, const FDeviceAuthorization& Device);
	KISMETAIRUNTIME_API FPollResult ParsePollResponse(EKismetAISignInFlow Flow, int32 HttpCode, const FString& Body, int64 NowUnix);

	// Step 3, for Meta, Copilot and Codex: turn the grant into the credential.
	KISMETAIRUNTIME_API bool HasExchangeStep(EKismetAISignInFlow Flow);
	KISMETAIRUNTIME_API FRequest BuildExchangeRequest(EKismetAISignInFlow Flow, const FOptions& Options, const FPollResult& Poll);
	KISMETAIRUNTIME_API bool ParseExchangeResponse(EKismetAISignInFlow Flow, const FOptions& Options, const FPollResult& Poll,
		int32 HttpCode, const FString& Body, int64 NowUnix, FKismetAISignInCredential& Out, FString& OutError);

	// Renewal. bOutSignInAgain: the provider refused the stored grant, so only a
	// new sign-in helps (the stored credential should be cleared).
	KISMETAIRUNTIME_API FRequest BuildRefreshRequest(EKismetAISignInFlow Flow, const FKismetAISignInCredential& Current);
	KISMETAIRUNTIME_API bool ParseRefreshResponse(EKismetAISignInFlow Flow, const FKismetAISignInCredential& Current,
		int32 HttpCode, const FString& Body, int64 NowUnix, FKismetAISignInCredential& Out, FString& OutError, bool& bOutSignInAgain);

	// Headers a signed-in request carries besides the bearer token (Codex
	// account and originator, Copilot client headers). Empty for the others.
	KISMETAIRUNTIME_API TArray<FString> RequestHeaders(EKismetAISignInFlow Flow, const FKismetAISignInCredential& Credential);

	// --- running a flow -----------------------------------------------------

	struct FProgress
	{
		enum class EStage : uint8 { ShowCode, Finishing, Done, Failed };
		EStage Stage = EStage::Failed;
		FDeviceAuthorization Device;   // ShowCode
		FString Error;                 // Failed
	};
	using FProgressCallback = TFunction<void(const FProgress&)>;

	// Start signing ProviderId in. OnProgress fires on the game thread: ShowCode
	// once the code is known, Finishing during an exchange, then Done (the store
	// holds the credential) or Failed. A second Begin for the same profile
	// cancels the first.
	KISMETAIRUNTIME_API void Begin(const FString& ProviderId, EKismetAISignInFlow Flow, const FOptions& Options, FProgressCallback OnProgress);
	// Stop a sign-in that has not finished. Its callback does not fire again.
	KISMETAIRUNTIME_API void Cancel(const FString& ProviderId);
	KISMETAIRUNTIME_API bool IsInProgress(const FString& ProviderId);

	// Renew ProviderId's access token now. OnDone(bOk, Error) on the game thread;
	// a refused grant clears the stored credential first.
	KISMETAIRUNTIME_API void Refresh(const FString& ProviderId, EKismetAISignInFlow Flow, TFunction<void(bool, const FString&)> OnDone);
	// Renew every signed-in profile whose token expires within MarginSeconds.
	// Called on a timer by the editor module; safe to call often.
	KISMETAIRUNTIME_API void RefreshDue(int64 MarginSeconds);
}
