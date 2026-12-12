// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAISignIn.h"

#include "KismetAIKeyStore.h"
#include "KismetAIProviderProfile.h"

#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "GenericPlatform/GenericPlatformHttp.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Misc/Base64.h"
#include "Misc/DateTime.h"
#include "Misc/ScopeLock.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

DEFINE_LOG_CATEGORY_STATIC(LogKismetAISignIn, Log, All);

namespace
{
	// Client ids and endpoints, as the pi coding agent uses them (see the header).
	const TCHAR* KimiClientId = TEXT("17e5f671-d194-4dfb-9706-5516cb48c098");
	const TCHAR* KimiAuthHost = TEXT("https://auth.kimi.com");

	const TCHAR* XaiClientId = TEXT("b1a00492-073a-47ea-816f-4c329264a828");
	const TCHAR* XaiScope = TEXT("openid profile email offline_access grok-cli:access api:access");
	const TCHAR* XaiDeviceCodeUrl = TEXT("https://auth.x.ai/oauth2/device/code");
	const TCHAR* XaiTokenUrl = TEXT("https://auth.x.ai/oauth2/token");
	const int64 XaiRefreshSkewSeconds = 5 * 60;
	const int64 XaiDefaultLifetimeSeconds = 3600;

	const TCHAR* MetaClientId = TEXT("1031625952748946");
	const TCHAR* MetaDeviceAuthorizationUrl = TEXT("https://auth.meta.com/oidc/device/authorization/");
	const TCHAR* MetaDeviceTokenUrl = TEXT("https://auth.meta.com/oidc/device/token/");
	const TCHAR* MetaKeyMintUrl = TEXT("https://api.meta.ai/muse-code/key");
	const int64 MetaKeyLifetimeSeconds = 24 * 60 * 60;

	const TCHAR* CopilotClientId = TEXT("Iv1.b507a08c87ecfe98");
	const TCHAR* CopilotUserAgent = TEXT("GitHubCopilotChat/0.35.0");
	const int64 CopilotRefreshSkewSeconds = 5 * 60;

	const TCHAR* CodexClientId = TEXT("app_EMoamEEZ73f0CkXaXp7hrann");
	const TCHAR* CodexTokenUrl = TEXT("https://auth.openai.com/oauth/token");
	const TCHAR* CodexDeviceUserCodeUrl = TEXT("https://auth.openai.com/api/accounts/deviceauth/usercode");
	const TCHAR* CodexDeviceTokenUrl = TEXT("https://auth.openai.com/api/accounts/deviceauth/token");
	const TCHAR* CodexDeviceVerificationUrl = TEXT("https://auth.openai.com/codex/device");
	const TCHAR* CodexDeviceRedirectUrl = TEXT("https://auth.openai.com/deviceauth/callback");
	const TCHAR* CodexJwtClaim = TEXT("https://api.openai.com/auth");

	const int32 DefaultPollIntervalSeconds = 5;      // RFC 8628 section 3.2
	const int32 SlowDownIncrementSeconds = 5;        // RFC 8628 section 3.5
	const int32 DefaultDeviceCodeLifetimeSeconds = 15 * 60;
	const float RequestTimeoutSeconds = 30.f;

	const TCHAR* DeviceGrantType = TEXT("urn:ietf:params:oauth:grant-type:device_code");

	FString FormEncode(const TArray<TPair<FString, FString>>& Fields)
	{
		FString Out;
		for (const TPair<FString, FString>& Field : Fields)
		{
			if (!Out.IsEmpty()) Out += TEXT("&");
			Out += FGenericPlatformHttp::UrlEncode(Field.Key) + TEXT("=") + FGenericPlatformHttp::UrlEncode(Field.Value);
		}
		return Out;
	}

	KismetAISignIn::FRequest FormPost(const FString& Url, const TArray<TPair<FString, FString>>& Fields)
	{
		KismetAISignIn::FRequest Request;
		Request.Url = Url;
		Request.Headers.Add(TEXT("Content-Type"), TEXT("application/x-www-form-urlencoded"));
		Request.Headers.Add(TEXT("Accept"), TEXT("application/json"));
		Request.Body = FormEncode(Fields);
		return Request;
	}

	KismetAISignIn::FRequest JsonPost(const FString& Url, const TSharedRef<FJsonObject>& Object)
	{
		KismetAISignIn::FRequest Request;
		Request.Url = Url;
		Request.Headers.Add(TEXT("Content-Type"), TEXT("application/json"));
		Request.Headers.Add(TEXT("Accept"), TEXT("application/json"));
		TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Request.Body);
		FJsonSerializer::Serialize(Object, Writer);
		return Request;
	}

	TSharedPtr<FJsonObject> ParseObject(const FString& Body)
	{
		TSharedPtr<FJsonObject> Object;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Body);
		if (!FJsonSerializer::Deserialize(Reader, Object) || !Object.IsValid())
		{
			return nullptr;
		}
		return Object;
	}

	FString StringField(const TSharedPtr<FJsonObject>& Object, const TCHAR* Field)
	{
		FString Value;
		if (Object.IsValid())
		{
			Object->TryGetStringField(Field, Value);
		}
		return Value;
	}

	// A positive finite number, else 0.
	double PositiveNumber(const TSharedPtr<FJsonObject>& Object, const TCHAR* Field)
	{
		double Value = 0.0;
		if (Object.IsValid() && Object->TryGetNumberField(Field, Value) && FMath::IsFinite(Value) && Value > 0.0)
		{
			return Value;
		}
		return 0.0;
	}

	bool IsOk(int32 HttpCode)
	{
		return HttpCode >= 200 && HttpCode < 300;
	}

	// Never the body verbatim past this length: an error page is not worth a wall of log.
	FString Brief(const FString& Body)
	{
		return Body.Len() > 300 ? Body.Left(300) + TEXT("...") : Body;
	}

	FString OAuthErrorDetail(const TSharedPtr<FJsonObject>& Object)
	{
		for (const TCHAR* Key : { TEXT("error_description"), TEXT("detail"), TEXT("message"), TEXT("error") })
		{
			const FString Value = StringField(Object, Key).TrimStartAndEnd();
			if (!Value.IsEmpty())
			{
				return TEXT(": ") + Value;
			}
		}
		return FString();
	}

	FString CopilotDomain(const KismetAISignIn::FOptions& Options)
	{
		const FString Domain = KismetAISignIn::NormalizeDomain(Options.EnterpriseDomain);
		return Domain.IsEmpty() ? FString(TEXT("github.com")) : Domain;
	}

	void AddCopilotClientHeaders(TMap<FString, FString>& Headers)
	{
		Headers.Add(TEXT("User-Agent"), CopilotUserAgent);
		Headers.Add(TEXT("Editor-Version"), TEXT("vscode/1.107.0"));
		Headers.Add(TEXT("Editor-Plugin-Version"), TEXT("copilot-chat/0.35.0"));
		Headers.Add(TEXT("Copilot-Integration-Id"), TEXT("vscode-chat"));
	}

	KismetAISignIn::FRequest CopilotTokenRequest(const FString& GitHubToken, const FString& EnterpriseDomain)
	{
		const FString Domain = EnterpriseDomain.IsEmpty() ? FString(TEXT("github.com")) : EnterpriseDomain;
		KismetAISignIn::FRequest Request;
		Request.Verb = TEXT("GET");
		Request.Url = FString::Printf(TEXT("https://api.%s/copilot_internal/v2/token"), *Domain);
		Request.Headers.Add(TEXT("Accept"), TEXT("application/json"));
		Request.Headers.Add(TEXT("Authorization"), FString::Printf(TEXT("Bearer %s"), *GitHubToken));
		AddCopilotClientHeaders(Request.Headers);
		return Request;
	}

	bool ParseCopilotToken(const FString& GitHubToken, const FString& EnterpriseDomain, int32 HttpCode, const FString& Body,
		FKismetAISignInCredential& Out, FString& OutError)
	{
		if (!IsOk(HttpCode))
		{
			OutError = FString::Printf(TEXT("GitHub Copilot token request failed (HTTP %d): %s"), HttpCode, *Brief(Body));
			return false;
		}
		const TSharedPtr<FJsonObject> Object = ParseObject(Body);
		const FString Token = StringField(Object, TEXT("token"));
		const double ExpiresAt = PositiveNumber(Object, TEXT("expires_at"));
		if (Token.IsEmpty() || ExpiresAt <= 0.0)
		{
			OutError = TEXT("Invalid Copilot token response");
			return false;
		}
		Out = FKismetAISignInCredential();
		Out.Access = Token;
		Out.Refresh = GitHubToken;
		Out.ExpiresAtUnix = static_cast<int64>(ExpiresAt) - CopilotRefreshSkewSeconds;
		if (!EnterpriseDomain.IsEmpty())
		{
			Out.Extra.Add(TEXT("enterprise_domain"), EnterpriseDomain);
		}
		return true;
	}

	KismetAISignIn::FRequest MetaMintRequest(const FString& IdentityToken)
	{
		KismetAISignIn::FRequest Request;
		Request.Url = MetaKeyMintUrl;
		Request.Headers.Add(TEXT("Accept"), TEXT("application/json"));
		Request.Headers.Add(TEXT("Authorization"), FString::Printf(TEXT("Bearer %s"), *IdentityToken));
		Request.Headers.Add(TEXT("Content-Type"), TEXT("application/json"));
		Request.Headers.Add(TEXT("x-api-version"), TEXT("1.0.0"));
		Request.Body = TEXT("{}");
		return Request;
	}

	// Meta's identity token cannot be renewed: 401/403 from the mint means the
	// session is over and only a new sign-in helps.
	bool ParseMetaMint(const FString& IdentityToken, int32 HttpCode, const FString& Body, int64 NowUnix,
		FKismetAISignInCredential& Out, FString& OutError, bool& bOutSignInAgain)
	{
		const TSharedPtr<FJsonObject> Object = ParseObject(Body);
		if (HttpCode == 401 || HttpCode == 403)
		{
			bOutSignInAgain = true;
			OutError = FString::Printf(TEXT("Meta session expired (HTTP %d). Sign in again%s"), HttpCode, *OAuthErrorDetail(Object));
			return false;
		}
		if (!IsOk(HttpCode))
		{
			OutError = FString::Printf(TEXT("Meta API key request failed (HTTP %d)%s"), HttpCode, *OAuthErrorDetail(Object));
			return false;
		}
		const FString ApiKey = StringField(Object, TEXT("api_key"));
		if (ApiKey.IsEmpty())
		{
			const FString ActionUrl = StringField(Object, TEXT("action_url"));
			OutError = TEXT("Meta did not issue an API key.");
			if (KismetAISignIn::IsTrustedHttpUrl(ActionUrl))
			{
				OutError += TEXT(" Complete setup at ") + ActionUrl;
			}
			return false;
		}
		Out = FKismetAISignInCredential();
		Out.Access = ApiKey;
		Out.Refresh = IdentityToken;
		Out.ExpiresAtUnix = NowUnix + MetaKeyLifetimeSeconds;
		return true;
	}

	// access_token + refresh_token + expires_in, all required (Kimi, Codex).
	bool ParseStrictTokens(const TCHAR* Who, const TSharedPtr<FJsonObject>& Object, int64 NowUnix,
		FKismetAISignInCredential& Out, FString& OutError)
	{
		const FString Access = StringField(Object, TEXT("access_token"));
		const FString Refresh = StringField(Object, TEXT("refresh_token"));
		const double ExpiresIn = PositiveNumber(Object, TEXT("expires_in"));
		if (Access.IsEmpty() || Refresh.IsEmpty() || ExpiresIn <= 0.0)
		{
			OutError = FString::Printf(TEXT("%s token response is missing fields"), Who);
			return false;
		}
		Out = FKismetAISignInCredential();
		Out.Access = Access;
		Out.Refresh = Refresh;
		Out.ExpiresAtUnix = NowUnix + static_cast<int64>(ExpiresIn);
		return true;
	}

	bool AttachCodexAccount(FKismetAISignInCredential& Credential, FString& OutError)
	{
		const TSharedPtr<FJsonObject> Payload = KismetAISignIn::DecodeJwtPayload(Credential.Access);
		const TSharedPtr<FJsonObject>* Auth = nullptr;
		FString AccountId;
		if (Payload.IsValid() && Payload->TryGetObjectField(CodexJwtClaim, Auth) && Auth && Auth->IsValid())
		{
			(*Auth)->TryGetStringField(TEXT("chatgpt_account_id"), AccountId);
		}
		if (AccountId.IsEmpty())
		{
			OutError = TEXT("The ChatGPT sign-in returned no account id");
			return false;
		}
		Credential.Extra.Add(TEXT("account_id"), AccountId);
		return true;
	}

	// xAI may omit refresh_token on a refresh that does not rotate it.
	bool ParseXaiTokens(const TSharedPtr<FJsonObject>& Object, const FString& PreviousRefresh, int64 NowUnix,
		FKismetAISignInCredential& Out, FString& OutError)
	{
		const FString Access = StringField(Object, TEXT("access_token"));
		FString Refresh = StringField(Object, TEXT("refresh_token"));
		if (Refresh.IsEmpty())
		{
			Refresh = PreviousRefresh;
		}
		if (Access.IsEmpty() || Refresh.IsEmpty())
		{
			OutError = TEXT("xAI token response is missing fields");
			return false;
		}
		double ExpiresIn = static_cast<double>(XaiDefaultLifetimeSeconds);
		if (Object->HasField(TEXT("expires_in")))
		{
			ExpiresIn = PositiveNumber(Object, TEXT("expires_in"));
			if (ExpiresIn <= 0.0)
			{
				OutError = TEXT("xAI token response has an invalid expires_in");
				return false;
			}
		}
		Out = FKismetAISignInCredential();
		Out.Access = Access;
		Out.Refresh = Refresh;
		Out.ExpiresAtUnix = NowUnix + static_cast<int64>(ExpiresIn) - XaiRefreshSkewSeconds;
		return true;
	}

	// The standard RFC 8628 error field shared by Kimi, xAI, Meta and GitHub.
	bool ParseStandardPollError(const TCHAR* Who, const TSharedPtr<FJsonObject>& Object, int32 HttpCode, KismetAISignIn::FPollResult& Result)
	{
		const FString Error = StringField(Object, TEXT("error"));
		if (Error == TEXT("authorization_pending"))
		{
			Result.Status = KismetAISignIn::EPollStatus::Pending;
			return true;
		}
		if (Error == TEXT("slow_down"))
		{
			Result.Status = KismetAISignIn::EPollStatus::SlowDown;
			Result.SlowDownIntervalSeconds = static_cast<int32>(PositiveNumber(Object, TEXT("interval")));
			return true;
		}
		Result.Status = KismetAISignIn::EPollStatus::Failed;
		if (Error == TEXT("expired_token"))
		{
			Result.Error = FString::Printf(TEXT("The %s sign-in code expired. Start again."), Who);
			return true;
		}
		if (Error == TEXT("access_denied") || Error == TEXT("authorization_denied"))
		{
			Result.Error = FString::Printf(TEXT("The %s sign-in was denied."), Who);
			return true;
		}
		Result.Error = FString::Printf(TEXT("%s sign-in failed (HTTP %d)%s"), Who, HttpCode, *OAuthErrorDetail(Object));
		return true;
	}

	int64 NowUnix()
	{
		return FDateTime::UtcNow().ToUnixTimestamp();
	}

	void RunOnGameThread(TFunction<void()> Fn)
	{
		if (IsInGameThread())
		{
			Fn();
		}
		else
		{
			AsyncTask(ENamedThreads::GameThread, MoveTemp(Fn));
		}
	}

	// Send Request; OnDone(bConnected, HttpCode, Body) on the game thread.
	void Send(const KismetAISignIn::FRequest& Request, TFunction<void(bool, int32, const FString&)> OnDone)
	{
		const TSharedRef<IHttpRequest> Http = FHttpModule::Get().CreateRequest();
		Http->SetVerb(Request.Verb);
		Http->SetURL(Request.Url);
		Http->SetTimeout(RequestTimeoutSeconds);
		for (const TPair<FString, FString>& Header : Request.Headers)
		{
			Http->SetHeader(Header.Key, Header.Value);
		}
		if (!Request.Body.IsEmpty())
		{
			Http->SetContentAsString(Request.Body);
		}
		Http->OnProcessRequestComplete().BindLambda(
			[OnDone = MoveTemp(OnDone)](FHttpRequestPtr, FHttpResponsePtr Response, bool bOk)
			{
				const bool bConnected = bOk && Response.IsValid();
				const int32 Code = bConnected ? Response->GetResponseCode() : 0;
				const FString Body = bConnected ? Response->GetContentAsString() : FString();
				RunOnGameThread([OnDone, bConnected, Code, Body]() { OnDone(bConnected, Code, Body); });
			});
		Http->ProcessRequest();
	}

	// One sign-in in flight. Every step runs on the game thread.
	struct FSession
	{
		FString ProviderId;
		EKismetAISignInFlow Flow = EKismetAISignInFlow::None;
		KismetAISignIn::FOptions Options;
		KismetAISignIn::FProgressCallback OnProgress;
		KismetAISignIn::FDeviceAuthorization Device;
		int32 IntervalSeconds = DefaultPollIntervalSeconds;
		int64 DeadlineUnix = 0;
		bool bCancelled = false;
	};

	TMap<FString, TSharedPtr<FSession>>& Sessions()
	{
		static TMap<FString, TSharedPtr<FSession>> Map;
		return Map;
	}

	// Profiles with a refresh request in flight, so RefreshDue does not stack them.
	TSet<FString>& Refreshing()
	{
		static TSet<FString> Set;
		return Set;
	}

	void Finish(const TSharedPtr<FSession>& Session, KismetAISignIn::FProgress::EStage Stage, const FString& Error)
	{
		if (Session->bCancelled)
		{
			return;
		}
		Session->bCancelled = true;
		if (const TSharedPtr<FSession>* Current = Sessions().Find(Session->ProviderId); Current && *Current == Session)
		{
			Sessions().Remove(Session->ProviderId);
		}
		KismetAISignIn::FProgress Progress;
		Progress.Stage = Stage;
		Progress.Error = Error;
		if (Session->OnProgress)
		{
			Session->OnProgress(Progress);
		}
	}

	void Complete(const TSharedPtr<FSession>& Session, const FKismetAISignInCredential& Credential)
	{
		if (Session->bCancelled)
		{
			return;
		}
		FKismetAISignInStore::Get().Set(Session->ProviderId, Credential);
		UE_LOG(LogKismetAISignIn, Log, TEXT("Signed in to %s."), *Session->ProviderId);
		Finish(Session, KismetAISignIn::FProgress::EStage::Done, FString());
	}

	void Exchange(const TSharedPtr<FSession>& Session, const KismetAISignIn::FPollResult& Poll)
	{
		KismetAISignIn::FProgress Progress;
		Progress.Stage = KismetAISignIn::FProgress::EStage::Finishing;
		if (Session->OnProgress)
		{
			Session->OnProgress(Progress);
		}
		Send(KismetAISignIn::BuildExchangeRequest(Session->Flow, Session->Options, Poll),
			[Session, Poll](bool bConnected, int32 Code, const FString& Body)
			{
				if (Session->bCancelled)
				{
					return;
				}
				if (!bConnected)
				{
					Finish(Session, KismetAISignIn::FProgress::EStage::Failed, TEXT("Could not reach the sign-in server."));
					return;
				}
				FKismetAISignInCredential Credential;
				FString Error;
				if (!KismetAISignIn::ParseExchangeResponse(Session->Flow, Session->Options, Poll, Code, Body, NowUnix(), Credential, Error))
				{
					Finish(Session, KismetAISignIn::FProgress::EStage::Failed, Error);
					return;
				}
				Complete(Session, Credential);
			});
	}

	void SchedulePoll(const TSharedPtr<FSession>& Session);

	void Poll(const TSharedPtr<FSession>& Session)
	{
		if (Session->bCancelled)
		{
			return;
		}
		if (NowUnix() >= Session->DeadlineUnix)
		{
			Finish(Session, KismetAISignIn::FProgress::EStage::Failed, TEXT("The sign-in code expired before it was approved. Start again."));
			return;
		}
		Send(KismetAISignIn::BuildPollRequest(Session->Flow, Session->Options, Session->Device),
			[Session](bool bConnected, int32 Code, const FString& Body)
			{
				if (Session->bCancelled)
				{
					return;
				}
				if (!bConnected)
				{
					// A dropped connection is not a refusal: keep polling until the code expires.
					SchedulePoll(Session);
					return;
				}
				const KismetAISignIn::FPollResult Result = KismetAISignIn::ParsePollResponse(Session->Flow, Code, Body, NowUnix());
				switch (Result.Status)
				{
				case KismetAISignIn::EPollStatus::Pending:
					SchedulePoll(Session);
					break;
				case KismetAISignIn::EPollStatus::SlowDown:
					Session->IntervalSeconds = Result.SlowDownIntervalSeconds > 0
						? Result.SlowDownIntervalSeconds
						: Session->IntervalSeconds + SlowDownIncrementSeconds;
					SchedulePoll(Session);
					break;
				case KismetAISignIn::EPollStatus::Failed:
					Finish(Session, KismetAISignIn::FProgress::EStage::Failed, Result.Error);
					break;
				case KismetAISignIn::EPollStatus::Complete:
					if (KismetAISignIn::HasExchangeStep(Session->Flow))
					{
						Exchange(Session, Result);
					}
					else
					{
						Complete(Session, Result.Credential);
					}
					break;
				}
			});
	}

	void SchedulePoll(const TSharedPtr<FSession>& Session)
	{
		const float Delay = static_cast<float>(FMath::Max(1, Session->IntervalSeconds));
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([Session](float)
		{
			Poll(Session);
			return false;
		}), Delay);
	}
}

// --- credential ---------------------------------------------------------

FString FKismetAISignInCredential::ToJson() const
{
	const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
	Object->SetStringField(TEXT("access"), Access);
	Object->SetStringField(TEXT("refresh"), Refresh);
	// A string: JSON numbers are doubles, and this is a 64-bit timestamp.
	Object->SetStringField(TEXT("expires_at"), LexToString(ExpiresAtUnix));
	const TSharedRef<FJsonObject> ExtraObject = MakeShared<FJsonObject>();
	for (const TPair<FString, FString>& Pair : Extra)
	{
		ExtraObject->SetStringField(Pair.Key, Pair.Value);
	}
	Object->SetObjectField(TEXT("extra"), ExtraObject);
	FString Json;
	TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
		TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Json);
	FJsonSerializer::Serialize(Object, Writer);
	return Json;
}

bool FKismetAISignInCredential::FromJson(const FString& Json, FKismetAISignInCredential& Out)
{
	const TSharedPtr<FJsonObject> Object = ParseObject(Json);
	if (!Object.IsValid())
	{
		return false;
	}
	FKismetAISignInCredential Parsed;
	Parsed.Access = StringField(Object, TEXT("access"));
	Parsed.Refresh = StringField(Object, TEXT("refresh"));
	LexFromString(Parsed.ExpiresAtUnix, *StringField(Object, TEXT("expires_at")));
	const TSharedPtr<FJsonObject>* ExtraObject = nullptr;
	if (Object->TryGetObjectField(TEXT("extra"), ExtraObject) && ExtraObject && ExtraObject->IsValid())
	{
		for (const auto& Pair : (*ExtraObject)->Values)
		{
			FString Value;
			if (Pair.Value.IsValid() && Pair.Value->TryGetString(Value))
			{
				Parsed.Extra.Add(FString(Pair.Key), Value);
			}
		}
	}
	if (!Parsed.IsSet())
	{
		return false;
	}
	Out = MoveTemp(Parsed);
	return true;
}

// --- store --------------------------------------------------------------

FKismetAISignInStore& FKismetAISignInStore::Get()
{
	static FKismetAISignInStore Store;
	return Store;
}

FString FKismetAISignInStore::SlotFor(const FString& ProviderId)
{
	return ProviderId + TEXT("-signin");
}

bool FKismetAISignInStore::Find(const FString& ProviderId, FKismetAISignInCredential& Out) const
{
	FScopeLock Guard(&Lock);
	if (const FKismetAISignInCredential* Found = Credentials.Find(ProviderId))
	{
		Out = *Found;
		return true;
	}
	return false;
}

bool FKismetAISignInStore::Has(const FString& ProviderId) const
{
	FScopeLock Guard(&Lock);
	return Credentials.Contains(ProviderId);
}

void FKismetAISignInStore::Set(const FString& ProviderId, const FKismetAISignInCredential& Credential, bool bPersist)
{
	{
		FScopeLock Guard(&Lock);
		Credentials.Add(ProviderId, Credential);
	}
	if (bPersist && !KismetAIKeyStore::SaveProviderKey(SlotFor(ProviderId), Credential.ToJson()))
	{
		UE_LOG(LogKismetAISignIn, Warning, TEXT("Could not store the %s sign-in; it lasts until the editor closes."), *ProviderId);
	}
}

void FKismetAISignInStore::Clear(const FString& ProviderId, bool bPersist)
{
	{
		FScopeLock Guard(&Lock);
		Credentials.Remove(ProviderId);
	}
	if (bPersist)
	{
		KismetAIKeyStore::ClearProviderKey(SlotFor(ProviderId));
	}
}

bool FKismetAISignInStore::LoadPersisted(const FString& ProviderId)
{
	FString Json;
	FKismetAISignInCredential Credential;
	if (!KismetAIKeyStore::LoadProviderKey(SlotFor(ProviderId), Json) || !FKismetAISignInCredential::FromJson(Json, Credential))
	{
		return false;
	}
	FScopeLock Guard(&Lock);
	Credentials.Add(ProviderId, MoveTemp(Credential));
	return true;
}

// --- helpers ------------------------------------------------------------

bool KismetAISignIn::ParseFlow(const FString& Name, EKismetAISignInFlow& Out)
{
	if (Name.IsEmpty())                     { Out = EKismetAISignInFlow::None; return true; }
	if (Name == TEXT("kimi-coding"))        { Out = EKismetAISignInFlow::KimiCoding; return true; }
	if (Name == TEXT("xai"))                { Out = EKismetAISignInFlow::Xai; return true; }
	if (Name == TEXT("meta"))               { Out = EKismetAISignInFlow::Meta; return true; }
	if (Name == TEXT("github-copilot"))     { Out = EKismetAISignInFlow::GitHubCopilot; return true; }
	if (Name == TEXT("openai-codex"))       { Out = EKismetAISignInFlow::OpenAICodex; return true; }
	return false;
}

FString KismetAISignIn::FlowName(EKismetAISignInFlow Flow)
{
	switch (Flow)
	{
	case EKismetAISignInFlow::KimiCoding:    return TEXT("kimi-coding");
	case EKismetAISignInFlow::Xai:           return TEXT("xai");
	case EKismetAISignInFlow::Meta:          return TEXT("meta");
	case EKismetAISignInFlow::GitHubCopilot: return TEXT("github-copilot");
	case EKismetAISignInFlow::OpenAICodex:   return TEXT("openai-codex");
	default:                                 return FString();
	}
}

FString KismetAISignIn::NormalizeDomain(const FString& Input)
{
	FString Host = Input.TrimStartAndEnd();
	if (Host.IsEmpty())
	{
		return FString();
	}
	int32 SchemeEnd = INDEX_NONE;
	if (Host.FindChar(TEXT(':'), SchemeEnd) && Host.Mid(SchemeEnd, 3) == TEXT("://"))
	{
		Host = Host.Mid(SchemeEnd + 3);
	}
	int32 Cut = INDEX_NONE;
	for (const TCHAR Stop : { TEXT('/'), TEXT('?'), TEXT('#') })
	{
		int32 Index = INDEX_NONE;
		if (Host.FindChar(Stop, Index) && (Cut == INDEX_NONE || Index < Cut))
		{
			Cut = Index;
		}
	}
	if (Cut != INDEX_NONE)
	{
		Host = Host.Left(Cut);
	}
	// user@host and host:port carry more than a host name.
	int32 At = INDEX_NONE;
	if (Host.FindLastChar(TEXT('@'), At))
	{
		Host = Host.Mid(At + 1);
	}
	int32 Colon = INDEX_NONE;
	if (Host.FindChar(TEXT(':'), Colon))
	{
		Host = Host.Left(Colon);
	}
	Host = Host.ToLower();
	if (Host.IsEmpty())
	{
		return FString();
	}
	for (const TCHAR Ch : Host)
	{
		const bool bAllowed = (Ch >= TEXT('a') && Ch <= TEXT('z')) || (Ch >= TEXT('0') && Ch <= TEXT('9')) || Ch == TEXT('.') || Ch == TEXT('-');
		if (!bAllowed)
		{
			return FString();
		}
	}
	return Host;
}

bool KismetAISignIn::IsTrustedHttpUrl(const FString& Url)
{
	const FString Trimmed = Url.TrimStartAndEnd();
	const bool bHttp = Trimmed.StartsWith(TEXT("https://"), ESearchCase::IgnoreCase) || Trimmed.StartsWith(TEXT("http://"), ESearchCase::IgnoreCase);
	if (!bHttp)
	{
		return false;
	}
	for (const TCHAR Ch : Trimmed)
	{
		// Nothing a shell or a URL handler could read as more than one address.
		if (Ch <= TEXT(' ') || Ch == TEXT('"') || Ch == TEXT('\'') || Ch == TEXT('<') || Ch == TEXT('>') || Ch == TEXT('`') || Ch == TEXT('\\'))
		{
			return false;
		}
	}
	return true;
}

TSharedPtr<FJsonObject> KismetAISignIn::DecodeJwtPayload(const FString& Token)
{
	TArray<FString> Parts;
	Token.ParseIntoArray(Parts, TEXT("."), false);
	if (Parts.Num() != 3)
	{
		return nullptr;
	}
	// base64url -> base64, with the padding JWTs leave off.
	FString Payload = Parts[1].Replace(TEXT("-"), TEXT("+")).Replace(TEXT("_"), TEXT("/"));
	while (Payload.Len() % 4 != 0)
	{
		Payload += TEXT("=");
	}
	TArray<uint8> Bytes;
	if (!FBase64::Decode(Payload, Bytes) || Bytes.Num() == 0)
	{
		return nullptr;
	}
	const FUTF8ToTCHAR Converted(reinterpret_cast<const ANSICHAR*>(Bytes.GetData()), Bytes.Num());
	return ParseObject(FString(Converted.Length(), Converted.Get()));
}

FString KismetAISignIn::CopilotBaseUrl(const FString& CopilotToken, const FString& EnterpriseDomain)
{
	// Token format: tid=...;exp=...;proxy-ep=proxy.individual.githubcopilot.com;...
	TArray<FString> Fields;
	CopilotToken.ParseIntoArray(Fields, TEXT(";"), true);
	for (const FString& Field : Fields)
	{
		FString Host;
		if (Field.Split(TEXT("proxy-ep="), nullptr, &Host) && Field.StartsWith(TEXT("proxy-ep=")))
		{
			Host = NormalizeDomain(Host);
			if (!Host.IsEmpty())
			{
				if (Host.StartsWith(TEXT("proxy.")))
				{
					Host = TEXT("api.") + Host.Mid(6);
				}
				return TEXT("https://") + Host;
			}
		}
	}
	if (!EnterpriseDomain.IsEmpty())
	{
		return TEXT("https://copilot-api.") + EnterpriseDomain;
	}
	return TEXT("https://api.individual.githubcopilot.com");
}

// --- step 1: device code -------------------------------------------------

KismetAISignIn::FRequest KismetAISignIn::BuildStartRequest(EKismetAISignInFlow Flow, const FOptions& Options)
{
	switch (Flow)
	{
	case EKismetAISignInFlow::KimiCoding:
		return FormPost(FString(KimiAuthHost) + TEXT("/api/oauth/device_authorization"), { { TEXT("client_id"), KimiClientId } });
	case EKismetAISignInFlow::Xai:
		return FormPost(XaiDeviceCodeUrl, { { TEXT("client_id"), XaiClientId }, { TEXT("scope"), XaiScope }, { TEXT("referrer"), TEXT("kismet") } });
	case EKismetAISignInFlow::Meta:
		return FormPost(MetaDeviceAuthorizationUrl, { { TEXT("client_id"), MetaClientId } });
	case EKismetAISignInFlow::GitHubCopilot:
	{
		FRequest Request = FormPost(FString::Printf(TEXT("https://%s/login/device/code"), *CopilotDomain(Options)),
			{ { TEXT("client_id"), CopilotClientId }, { TEXT("scope"), TEXT("read:user") } });
		Request.Headers.Add(TEXT("User-Agent"), CopilotUserAgent);
		return Request;
	}
	case EKismetAISignInFlow::OpenAICodex:
	{
		const TSharedRef<FJsonObject> Body = MakeShared<FJsonObject>();
		Body->SetStringField(TEXT("client_id"), CodexClientId);
		return JsonPost(CodexDeviceUserCodeUrl, Body);
	}
	default:
		return FRequest();
	}
}

bool KismetAISignIn::ParseStartResponse(EKismetAISignInFlow Flow, int32 HttpCode, const FString& Body,
	FDeviceAuthorization& Out, FString& OutError)
{
	const TSharedPtr<FJsonObject> Object = ParseObject(Body);
	if (!IsOk(HttpCode))
	{
		OutError = (Flow == EKismetAISignInFlow::OpenAICodex && HttpCode == 404)
			? FString(TEXT("Device code sign-in is not enabled for this ChatGPT account or workspace."))
			: FString::Printf(TEXT("The sign-in server refused the request (HTTP %d)%s"), HttpCode, *OAuthErrorDetail(Object));
		return false;
	}
	if (!Object.IsValid())
	{
		OutError = TEXT("The sign-in server sent an unreadable reply.");
		return false;
	}

	FDeviceAuthorization Device;
	Device.UserCode = StringField(Object, TEXT("user_code"));
	if (Flow == EKismetAISignInFlow::OpenAICodex)
	{
		Device.DeviceCode = StringField(Object, TEXT("device_auth_id"));
		Device.VerificationUrl = CodexDeviceVerificationUrl;
		Device.ExpiresInSeconds = DefaultDeviceCodeLifetimeSeconds;
		// The interval arrives as a number or as a string holding one.
		double Interval = 0.0;
		if (!Object->TryGetNumberField(TEXT("interval"), Interval))
		{
			const FString IntervalText = StringField(Object, TEXT("interval")).TrimStartAndEnd();
			if (IntervalText.IsEmpty() || !IntervalText.IsNumeric())
			{
				OutError = TEXT("The sign-in server sent an unreadable reply.");
				return false;
			}
			Interval = FCString::Atod(*IntervalText);
		}
		if (!FMath::IsFinite(Interval) || Interval < 0.0)
		{
			OutError = TEXT("The sign-in server sent an unreadable reply.");
			return false;
		}
		Device.IntervalSeconds = static_cast<int32>(Interval);
	}
	else
	{
		Device.DeviceCode = StringField(Object, TEXT("device_code"));
		const FString Complete = StringField(Object, TEXT("verification_uri_complete"));
		const FString Plain = StringField(Object, TEXT("verification_uri"));
		// GitHub shows the code on its own page; the others take it in the link.
		Device.VerificationUrl = (Flow != EKismetAISignInFlow::GitHubCopilot && IsTrustedHttpUrl(Complete)) ? Complete : Plain;
		const double Interval = PositiveNumber(Object, TEXT("interval"));
		Device.IntervalSeconds = Interval > 0.0 ? static_cast<int32>(Interval) : DefaultPollIntervalSeconds;
		const double ExpiresIn = PositiveNumber(Object, TEXT("expires_in"));
		Device.ExpiresInSeconds = ExpiresIn > 0.0 ? static_cast<int32>(ExpiresIn) : DefaultDeviceCodeLifetimeSeconds;
	}

	if (Device.DeviceCode.IsEmpty() || Device.UserCode.IsEmpty())
	{
		OutError = TEXT("The sign-in server sent an unreadable reply.");
		return false;
	}
	if (!IsTrustedHttpUrl(Device.VerificationUrl))
	{
		OutError = TEXT("The sign-in server sent a link that is not a web address.");
		return false;
	}
	Out = MoveTemp(Device);
	return true;
}

// --- step 2: poll ---------------------------------------------------------

KismetAISignIn::FRequest KismetAISignIn::BuildPollRequest(EKismetAISignInFlow Flow, const FOptions& Options, const FDeviceAuthorization& Device)
{
	switch (Flow)
	{
	case EKismetAISignInFlow::KimiCoding:
		return FormPost(FString(KimiAuthHost) + TEXT("/api/oauth/token"),
			{ { TEXT("client_id"), KimiClientId }, { TEXT("device_code"), Device.DeviceCode }, { TEXT("grant_type"), DeviceGrantType } });
	case EKismetAISignInFlow::Xai:
		return FormPost(XaiTokenUrl,
			{ { TEXT("grant_type"), DeviceGrantType }, { TEXT("client_id"), XaiClientId }, { TEXT("device_code"), Device.DeviceCode } });
	case EKismetAISignInFlow::Meta:
		return FormPost(MetaDeviceTokenUrl,
			{ { TEXT("grant_type"), DeviceGrantType }, { TEXT("device_code"), Device.DeviceCode }, { TEXT("client_id"), MetaClientId } });
	case EKismetAISignInFlow::GitHubCopilot:
	{
		FRequest Request = FormPost(FString::Printf(TEXT("https://%s/login/oauth/access_token"), *CopilotDomain(Options)),
			{ { TEXT("client_id"), CopilotClientId }, { TEXT("device_code"), Device.DeviceCode }, { TEXT("grant_type"), DeviceGrantType } });
		Request.Headers.Add(TEXT("User-Agent"), CopilotUserAgent);
		return Request;
	}
	case EKismetAISignInFlow::OpenAICodex:
	{
		const TSharedRef<FJsonObject> Body = MakeShared<FJsonObject>();
		Body->SetStringField(TEXT("device_auth_id"), Device.DeviceCode);
		Body->SetStringField(TEXT("user_code"), Device.UserCode);
		return JsonPost(CodexDeviceTokenUrl, Body);
	}
	default:
		return FRequest();
	}
}

KismetAISignIn::FPollResult KismetAISignIn::ParsePollResponse(EKismetAISignInFlow Flow, int32 HttpCode, const FString& Body, int64 Now)
{
	FPollResult Result;
	const TSharedPtr<FJsonObject> Object = ParseObject(Body);

	switch (Flow)
	{
	case EKismetAISignInFlow::KimiCoding:
		if (HttpCode >= 500)
		{
			Result.Error = FString::Printf(TEXT("Kimi Code sign-in failed (HTTP %d)"), HttpCode);
			return Result;
		}
		if (IsOk(HttpCode) && !StringField(Object, TEXT("access_token")).IsEmpty())
		{
			if (ParseStrictTokens(TEXT("Kimi Code"), Object, Now, Result.Credential, Result.Error))
			{
				Result.Status = EPollStatus::Complete;
			}
			return Result;
		}
		ParseStandardPollError(TEXT("Kimi Code"), Object, HttpCode, Result);
		return Result;

	case EKismetAISignInFlow::Xai:
		if (!Object.IsValid())
		{
			Result.Error = FString::Printf(TEXT("xAI sign-in returned an unreadable reply (HTTP %d)"), HttpCode);
			return Result;
		}
		if (IsOk(HttpCode))
		{
			if (ParseXaiTokens(Object, FString(), Now, Result.Credential, Result.Error))
			{
				Result.Status = EPollStatus::Complete;
			}
			return Result;
		}
		ParseStandardPollError(TEXT("xAI"), Object, HttpCode, Result);
		return Result;

	case EKismetAISignInFlow::Meta:
		if (IsOk(HttpCode) && !StringField(Object, TEXT("access_token")).IsEmpty())
		{
			Result.Status = EPollStatus::Complete;
			Result.Grant = StringField(Object, TEXT("access_token"));
			return Result;
		}
		ParseStandardPollError(TEXT("Meta"), Object, HttpCode, Result);
		return Result;

	case EKismetAISignInFlow::GitHubCopilot:
		// GitHub answers 200 for pending and for errors; the body says which.
		if (!IsOk(HttpCode) || !Object.IsValid())
		{
			Result.Error = FString::Printf(TEXT("GitHub sign-in failed (HTTP %d)"), HttpCode);
			return Result;
		}
		if (!StringField(Object, TEXT("access_token")).IsEmpty())
		{
			Result.Status = EPollStatus::Complete;
			Result.Grant = StringField(Object, TEXT("access_token"));
			return Result;
		}
		if (StringField(Object, TEXT("error")).IsEmpty())
		{
			Result.Error = TEXT("GitHub sent an unreadable sign-in reply.");
			return Result;
		}
		ParseStandardPollError(TEXT("GitHub"), Object, HttpCode, Result);
		return Result;

	case EKismetAISignInFlow::OpenAICodex:
	{
		if (IsOk(HttpCode))
		{
			Result.Grant = StringField(Object, TEXT("authorization_code"));
			Result.CodeVerifier = StringField(Object, TEXT("code_verifier"));
			if (Result.Grant.IsEmpty() || Result.CodeVerifier.IsEmpty())
			{
				Result.Error = TEXT("ChatGPT sent an unreadable sign-in reply.");
				return Result;
			}
			Result.Status = EPollStatus::Complete;
			return Result;
		}
		// Not approved yet.
		if (HttpCode == 403 || HttpCode == 404)
		{
			Result.Status = EPollStatus::Pending;
			return Result;
		}
		// "error" is a string or an object with a code.
		FString ErrorCode = StringField(Object, TEXT("error"));
		const TSharedPtr<FJsonObject>* ErrorObject = nullptr;
		if (ErrorCode.IsEmpty() && Object.IsValid() && Object->TryGetObjectField(TEXT("error"), ErrorObject) && ErrorObject && ErrorObject->IsValid())
		{
			(*ErrorObject)->TryGetStringField(TEXT("code"), ErrorCode);
		}
		if (ErrorCode == TEXT("deviceauth_authorization_pending"))
		{
			Result.Status = EPollStatus::Pending;
			return Result;
		}
		if (ErrorCode == TEXT("slow_down"))
		{
			Result.Status = EPollStatus::SlowDown;
			return Result;
		}
		Result.Error = FString::Printf(TEXT("ChatGPT sign-in failed (HTTP %d): %s"), HttpCode, *Brief(Body));
		return Result;
	}

	default:
		Result.Error = TEXT("This provider has no sign-in.");
		return Result;
	}
}

// --- step 3: exchange -----------------------------------------------------

bool KismetAISignIn::HasExchangeStep(EKismetAISignInFlow Flow)
{
	return Flow == EKismetAISignInFlow::Meta || Flow == EKismetAISignInFlow::GitHubCopilot || Flow == EKismetAISignInFlow::OpenAICodex;
}

KismetAISignIn::FRequest KismetAISignIn::BuildExchangeRequest(EKismetAISignInFlow Flow, const FOptions& Options, const FPollResult& Poll)
{
	switch (Flow)
	{
	case EKismetAISignInFlow::Meta:
		return MetaMintRequest(Poll.Grant);
	case EKismetAISignInFlow::GitHubCopilot:
		return CopilotTokenRequest(Poll.Grant, NormalizeDomain(Options.EnterpriseDomain));
	case EKismetAISignInFlow::OpenAICodex:
	{
		FRequest Request = FormPost(CodexTokenUrl, {
			{ TEXT("grant_type"), TEXT("authorization_code") },
			{ TEXT("client_id"), CodexClientId },
			{ TEXT("code"), Poll.Grant },
			{ TEXT("code_verifier"), Poll.CodeVerifier },
			{ TEXT("redirect_uri"), CodexDeviceRedirectUrl } });
		return Request;
	}
	default:
		return FRequest();
	}
}

bool KismetAISignIn::ParseExchangeResponse(EKismetAISignInFlow Flow, const FOptions& Options, const FPollResult& Poll,
	int32 HttpCode, const FString& Body, int64 Now, FKismetAISignInCredential& Out, FString& OutError)
{
	switch (Flow)
	{
	case EKismetAISignInFlow::Meta:
	{
		bool bSignInAgain = false;
		return ParseMetaMint(Poll.Grant, HttpCode, Body, Now, Out, OutError, bSignInAgain);
	}
	case EKismetAISignInFlow::GitHubCopilot:
		return ParseCopilotToken(Poll.Grant, NormalizeDomain(Options.EnterpriseDomain), HttpCode, Body, Out, OutError);
	case EKismetAISignInFlow::OpenAICodex:
		if (!IsOk(HttpCode))
		{
			OutError = FString::Printf(TEXT("ChatGPT token exchange failed (HTTP %d): %s"), HttpCode, *Brief(Body));
			return false;
		}
		return ParseStrictTokens(TEXT("ChatGPT"), ParseObject(Body), Now, Out, OutError) && AttachCodexAccount(Out, OutError);
	default:
		OutError = TEXT("This provider has no exchange step.");
		return false;
	}
}

// --- refresh ----------------------------------------------------------------

KismetAISignIn::FRequest KismetAISignIn::BuildRefreshRequest(EKismetAISignInFlow Flow, const FKismetAISignInCredential& Current)
{
	switch (Flow)
	{
	case EKismetAISignInFlow::KimiCoding:
		return FormPost(FString(KimiAuthHost) + TEXT("/api/oauth/token"),
			{ { TEXT("client_id"), KimiClientId }, { TEXT("grant_type"), TEXT("refresh_token") }, { TEXT("refresh_token"), Current.Refresh } });
	case EKismetAISignInFlow::Xai:
		return FormPost(XaiTokenUrl,
			{ { TEXT("grant_type"), TEXT("refresh_token") }, { TEXT("client_id"), XaiClientId }, { TEXT("refresh_token"), Current.Refresh } });
	case EKismetAISignInFlow::Meta:
		return MetaMintRequest(Current.Refresh);
	case EKismetAISignInFlow::GitHubCopilot:
		return CopilotTokenRequest(Current.Refresh, Current.Extra.FindRef(TEXT("enterprise_domain")));
	case EKismetAISignInFlow::OpenAICodex:
	{
		FRequest Request = FormPost(CodexTokenUrl,
			{ { TEXT("grant_type"), TEXT("refresh_token") }, { TEXT("refresh_token"), Current.Refresh }, { TEXT("client_id"), CodexClientId } });
		return Request;
	}
	default:
		return FRequest();
	}
}

bool KismetAISignIn::ParseRefreshResponse(EKismetAISignInFlow Flow, const FKismetAISignInCredential& Current,
	int32 HttpCode, const FString& Body, int64 Now, FKismetAISignInCredential& Out, FString& OutError, bool& bOutSignInAgain)
{
	bOutSignInAgain = false;
	const TSharedPtr<FJsonObject> Object = ParseObject(Body);
	// The provider refused the stored grant, as opposed to being unreachable or busy.
	const bool bRefused = HttpCode == 401 || HttpCode == 403 || StringField(Object, TEXT("error")) == TEXT("invalid_grant");

	switch (Flow)
	{
	case EKismetAISignInFlow::KimiCoding:
	case EKismetAISignInFlow::Xai:
	case EKismetAISignInFlow::OpenAICodex:
	{
		const TCHAR* Who = Flow == EKismetAISignInFlow::KimiCoding ? TEXT("Kimi Code") : Flow == EKismetAISignInFlow::Xai ? TEXT("xAI") : TEXT("ChatGPT");
		if (!IsOk(HttpCode))
		{
			bOutSignInAgain = bRefused;
			OutError = FString::Printf(TEXT("%s token refresh failed (HTTP %d)%s"), Who, HttpCode, *OAuthErrorDetail(Object));
			return false;
		}
		if (!Object.IsValid())
		{
			OutError = FString::Printf(TEXT("%s token refresh returned an unreadable reply"), Who);
			return false;
		}
		if (Flow == EKismetAISignInFlow::Xai)
		{
			return ParseXaiTokens(Object, Current.Refresh, Now, Out, OutError);
		}
		if (!ParseStrictTokens(Who, Object, Now, Out, OutError))
		{
			return false;
		}
		return Flow != EKismetAISignInFlow::OpenAICodex || AttachCodexAccount(Out, OutError);
	}
	case EKismetAISignInFlow::Meta:
		return ParseMetaMint(Current.Refresh, HttpCode, Body, Now, Out, OutError, bOutSignInAgain);
	case EKismetAISignInFlow::GitHubCopilot:
		bOutSignInAgain = bRefused;
		return ParseCopilotToken(Current.Refresh, Current.Extra.FindRef(TEXT("enterprise_domain")), HttpCode, Body, Out, OutError);
	default:
		OutError = TEXT("This provider has no sign-in.");
		return false;
	}
}

TArray<FString> KismetAISignIn::RequestHeaders(EKismetAISignInFlow Flow, const FKismetAISignInCredential& Credential)
{
	TArray<FString> Headers;
	if (Flow == EKismetAISignInFlow::OpenAICodex)
	{
		Headers.Add(FString::Printf(TEXT("chatgpt-account-id: %s"), *Credential.Extra.FindRef(TEXT("account_id"))));
		// The Codex backend expects an originator on every request.
		Headers.Add(TEXT("originator: kismet"));
		Headers.Add(TEXT("OpenAI-Beta: responses=experimental"));
	}
	else if (Flow == EKismetAISignInFlow::GitHubCopilot)
	{
		TMap<FString, FString> Client;
		AddCopilotClientHeaders(Client);
		for (const TPair<FString, FString>& Pair : Client)
		{
			Headers.Add(FString::Printf(TEXT("%s: %s"), *Pair.Key, *Pair.Value));
		}
		Headers.Add(TEXT("Openai-Intent: conversation-edits"));
	}
	return Headers;
}

// --- running a flow ---------------------------------------------------------

void KismetAISignIn::Begin(const FString& ProviderId, EKismetAISignInFlow Flow, const FOptions& Options, FProgressCallback OnProgress)
{
	check(IsInGameThread());
	Cancel(ProviderId);

	const TSharedPtr<FSession> Session = MakeShared<FSession>();
	Session->ProviderId = ProviderId;
	Session->Flow = Flow;
	Session->Options = Options;
	Session->OnProgress = MoveTemp(OnProgress);
	Sessions().Add(ProviderId, Session);

	if (Flow == EKismetAISignInFlow::None)
	{
		Finish(Session, FProgress::EStage::Failed, TEXT("This provider has no sign-in."));
		return;
	}
	if (Flow == EKismetAISignInFlow::GitHubCopilot && !Options.EnterpriseDomain.TrimStartAndEnd().IsEmpty()
		&& NormalizeDomain(Options.EnterpriseDomain).IsEmpty())
	{
		Finish(Session, FProgress::EStage::Failed, TEXT("That is not a GitHub Enterprise domain."));
		return;
	}

	Send(BuildStartRequest(Flow, Options), [Session](bool bConnected, int32 Code, const FString& Body)
	{
		if (Session->bCancelled)
		{
			return;
		}
		if (!bConnected)
		{
			Finish(Session, FProgress::EStage::Failed, TEXT("Could not reach the sign-in server."));
			return;
		}
		FString Error;
		if (!ParseStartResponse(Session->Flow, Code, Body, Session->Device, Error))
		{
			Finish(Session, FProgress::EStage::Failed, Error);
			return;
		}
		Session->IntervalSeconds = FMath::Max(1, Session->Device.IntervalSeconds);
		Session->DeadlineUnix = NowUnix() + Session->Device.ExpiresInSeconds;

		FProgress Progress;
		Progress.Stage = FProgress::EStage::ShowCode;
		Progress.Device = Session->Device;
		if (Session->OnProgress)
		{
			Session->OnProgress(Progress);
		}
		SchedulePoll(Session);
	});
}

void KismetAISignIn::Cancel(const FString& ProviderId)
{
	check(IsInGameThread());
	TSharedPtr<FSession> Session;
	if (Sessions().RemoveAndCopyValue(ProviderId, Session) && Session.IsValid())
	{
		Session->bCancelled = true;
	}
}

bool KismetAISignIn::IsInProgress(const FString& ProviderId)
{
	check(IsInGameThread());
	return Sessions().Contains(ProviderId);
}

void KismetAISignIn::Refresh(const FString& ProviderId, EKismetAISignInFlow Flow, TFunction<void(bool, const FString&)> OnDone)
{
	check(IsInGameThread());
	FKismetAISignInCredential Current;
	if (!FKismetAISignInStore::Get().Find(ProviderId, Current) || Current.Refresh.IsEmpty())
	{
		if (OnDone) OnDone(false, TEXT("Not signed in."));
		return;
	}
	if (Refreshing().Contains(ProviderId))
	{
		if (OnDone) OnDone(false, TEXT("A refresh is already running."));
		return;
	}
	Refreshing().Add(ProviderId);
	Send(BuildRefreshRequest(Flow, Current), [ProviderId, Flow, Current, OnDone = MoveTemp(OnDone)](bool bConnected, int32 Code, const FString& Body)
	{
		Refreshing().Remove(ProviderId);
		if (!bConnected)
		{
			if (OnDone) OnDone(false, TEXT("Could not reach the sign-in server."));
			return;
		}
		// Signed out, or signed in again, while the request was out: leave that result alone.
		FKismetAISignInCredential Latest;
		if (!FKismetAISignInStore::Get().Find(ProviderId, Latest) || Latest.Refresh != Current.Refresh)
		{
			if (OnDone) OnDone(false, TEXT("The sign-in changed during the refresh."));
			return;
		}
		FKismetAISignInCredential Renewed;
		FString Error;
		bool bSignInAgain = false;
		if (!ParseRefreshResponse(Flow, Current, Code, Body, NowUnix(), Renewed, Error, bSignInAgain))
		{
			if (bSignInAgain)
			{
				FKismetAISignInStore::Get().Clear(ProviderId);
				UE_LOG(LogKismetAISignIn, Warning, TEXT("%s sign-in is no longer valid: %s"), *ProviderId, *Error);
			}
			else
			{
				UE_LOG(LogKismetAISignIn, Warning, TEXT("%s token refresh failed; will retry: %s"), *ProviderId, *Error);
			}
			if (OnDone) OnDone(false, Error);
			return;
		}
		FKismetAISignInStore::Get().Set(ProviderId, Renewed);
		if (OnDone) OnDone(true, FString());
	});
}

void KismetAISignIn::RefreshDue(int64 MarginSeconds)
{
	check(IsInGameThread());
	const int64 Now = NowUnix();
	for (const FKismetAIProviderProfile& Profile : FKismetAIProviderRegistry::Get().GetProfiles())
	{
		FKismetAISignInCredential Credential;
		if (Profile.SignIn == EKismetAISignInFlow::None
			|| !FKismetAISignInStore::Get().Find(Profile.Id, Credential)
			|| !Credential.NeedsRefresh(Now, MarginSeconds)
			|| Refreshing().Contains(Profile.Id))
		{
			continue;
		}
		Refresh(Profile.Id, Profile.SignIn, nullptr);
	}
}
