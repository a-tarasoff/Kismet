// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAIAgent.h"
#include "KismetAIEmbeddedConfig.h"
#include "KismetAIModelCatalog.h"
#include "KismetAIModelRegistry.h"
#include "KismetAIProviderProfile.h"
#include "Fakes/FixtureTransport.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/AutomationTest.h"

constexpr auto PlanModelsTestFlags =
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

namespace
{
	bool LoadShippedCatalog(FAutomationTestBase& Test, FKismetAIModelCatalog& Catalog)
	{
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("KismetAI"));
		if (!Test.TestNotNull(TEXT("KismetAI plugin"), Plugin.Get())) return false;
		FString Json;
		if (!Test.TestTrue(TEXT("Can read the shipped model catalog"), KismetAIEmbeddedConfig::LoadConfigFile(
			TEXT("models.json"), Plugin->GetBaseDir() / TEXT("Config") / TEXT("models.json"), Json))) return false;
		FString Error;
		return Test.TestTrue(TEXT("Shipped catalog loads: ") + Error, Catalog.LoadFromJson(Json, Error));
	}

	TArray<FKismetAIModelEntry> RowsOf(const TArray<FKismetAIModelEntry>& Rows, const FString& ProviderId)
	{
		return Rows.FilterByPredicate([&ProviderId](const FKismetAIModelEntry& Row) { return Row.Provider == ProviderId; });
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlanModels_VendorsGroupProfiles,
	"KismetAI.PlanModels.VendorsGroupProfiles", PlanModelsTestFlags)
bool FPlanModels_VendorsGroupProfiles::RunTest(const FString& Parameters)
{
	// The connect window shows one row per vendor, so every profile names one,
	// and the profiles of a shared vendor can be told apart.
	TMap<FString, TArray<FString>> OptionsByVendor;
	for (const FKismetAIProviderProfile& Profile : FKismetAIProviderRegistry::Get().GetProfiles())
	{
		TestFalse(Profile.Id + TEXT(": has a vendor"), Profile.Vendor.IsEmpty());
		OptionsByVendor.FindOrAdd(Profile.Vendor).Add(Profile.Option);
	}
	for (const TPair<FString, TArray<FString>>& Vendor : OptionsByVendor)
	{
		if (Vendor.Value.Num() < 2)
		{
			continue;
		}
		TSet<FString> Unique(Vendor.Value);
		TestEqual(Vendor.Key + TEXT(": options are distinct"), Unique.Num(), Vendor.Value.Num());
		TestFalse(Vendor.Key + TEXT(": no unnamed option"), Unique.Contains(FString()));
	}

	const FKismetAIProviderRegistry& Providers = FKismetAIProviderRegistry::Get();
	const FKismetAIProviderProfile* Key = Providers.Find(TEXT("openai"));
	const FKismetAIProviderProfile* Plan = Providers.Find(TEXT("openai-codex"));
	if (!TestNotNull(TEXT("openai"), Key) || !TestNotNull(TEXT("openai-codex"), Plan)) return false;
	TestEqual(TEXT("The ChatGPT plan is listed under OpenAI"), Plan->Vendor, Key->Vendor);
	TestTrue(TEXT("Qwen's four plans are one vendor"), OptionsByVendor.FindRef(TEXT("Qwen")).Num() == 4);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlanModels_StaticListWithoutEndpoint,
	"KismetAI.PlanModels.StaticListWithoutEndpoint", PlanModelsTestFlags)
bool FPlanModels_StaticListWithoutEndpoint::RunTest(const FString& Parameters)
{
	FKismetAIModelCatalog Catalog;
	if (!LoadShippedCatalog(*this, Catalog)) return false;
	const auto Fetcher = MakeShared<KismetAIFixtureTransport::FFixtureHttpFetcher>();
	FKismetAIModelRegistry Registry(Catalog, FKismetAIProviderRegistry::Get(), Fetcher, FString());
	const int32 PickerRowsBefore = Registry.GetPickerRows().Num();

	// The ChatGPT plan has no list endpoint: its rows come from the profile.
	const TArray<FKismetAIModelEntry> Codex = RowsOf(Registry.GetPlanRows(), TEXT("openai-codex"));
	if (!TestTrue(TEXT("The ChatGPT plan offers models"), Codex.Num() > 0)) return false;
	const FKismetAIModelEntry* Sol = Codex.FindByPredicate([](const FKismetAIModelEntry& Row) { return Row.Id == TEXT("gpt-6.1-sol"); });
	if (!TestNotNull(TEXT("gpt-6.1-sol is offered on the plan"), Sol)) return false;
	TestEqual(TEXT("A plan row is priced at nothing"), Sol->Price.Input, 0.0);
	TestEqual(TEXT("A plan row says where it came from"), Sol->ContextSource, FString(TEXT("plan")));

	// The same id stays a pay-per-use model in the catalog, with its facts shared.
	const FKismetAIModelEntry* Catalogued = Catalog.Find(TEXT("gpt-6.1-sol"));
	if (!TestNotNull(TEXT("gpt-6.1-sol is in the catalog"), Catalogued)) return false;
	TestEqual(TEXT("The catalog entry keeps its provider"), Catalogued->Provider, FString(TEXT("openai")));
	TestTrue(TEXT("The catalog entry keeps its price"), Catalogued->Price.Input > 0.0);
	TestEqual(TEXT("The plan row takes the model's effort levels"), Sol->Caps.EffortLevels, Catalogued->Caps.EffortLevels);
	TestEqual(TEXT("Plan rows do not join the catalog's picker rows"), Registry.GetPickerRows().Num(), PickerRowsBefore);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPlanModels_LiveListBecomesRows,
	"KismetAI.PlanModels.LiveListBecomesRows", PlanModelsTestFlags)
bool FPlanModels_LiveListBecomesRows::RunTest(const FString& Parameters)
{
	FKismetAIModelCatalog Catalog;
	if (!LoadShippedCatalog(*this, Catalog)) return false;
	const FKismetAIProviderProfile* Plan = FKismetAIProviderRegistry::Get().Find(TEXT("zai-coding"));
	if (!TestNotNull(TEXT("zai-coding"), Plan)) return false;
	const auto Fetcher = MakeShared<KismetAIFixtureTransport::FFixtureHttpFetcher>();
	FKismetAIModelRegistry Registry(Catalog, FKismetAIProviderRegistry::Get(), Fetcher, FString());

	FKismetAIAgentConfig Config;
	Config.bProviderEnvironmentResolved = true;

	// No key: the plan is never asked, and offers nothing.
	Registry.RefreshProvider(Config, *Plan);
	TestEqual(TEXT("No rows without a key"), RowsOf(Registry.GetPlanRows(), Plan->Id).Num(), 0);

	KismetAIProviders::SetApiKey(Config, Plan->KeySlot, TEXT("plan-key"));
	const FString ListUrl = KismetAIModelsApi::ExpandUrl(Plan->ModelsUrl, KismetAIProviders::GetBaseUrl(Config, *Plan));
	Fetcher->On(ListUrl, 200, TEXT(R"({"data":[{"id":"glm-5.3"},{"id":"embedding-3"},{"id":"glm-next-preview"}]})"));
	Registry.RefreshProvider(Config, *Plan);

	const TArray<FKismetAIModelEntry> Rows = RowsOf(Registry.GetPlanRows(), Plan->Id);
	TestEqual(TEXT("The plan's chat models become rows"), Rows.Num(), 2);
	TestTrue(TEXT("A model the catalog does not know is still offered"),
		Rows.ContainsByPredicate([](const FKismetAIModelEntry& Row) { return Row.Id == TEXT("glm-next-preview"); }));
	TestFalse(TEXT("An embedding model is not offered"),
		Rows.ContainsByPredicate([](const FKismetAIModelEntry& Row) { return Row.Id.Contains(TEXT("embedding")); }));

	// The pay-per-use Z.ai rows are untouched by the plan's list.
	const FKismetAIModelEntry* Catalogued = Catalog.Find(TEXT("glm-5.3"));
	if (!TestNotNull(TEXT("glm-5.3 is in the catalog"), Catalogued)) return false;
	TestEqual(TEXT("The catalog entry keeps its provider"), Catalogued->Provider, FString(TEXT("zai")));
	return true;
}
