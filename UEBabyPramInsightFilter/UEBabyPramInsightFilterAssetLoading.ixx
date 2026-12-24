module;

export module UEBabyPramInsightFilterAssetLoading;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;
}

export namespace UEBabyPram::InsightFilter
{
	// The parser which analyzes the async loading of the assets. It is the place for the loading time
	// statistics and the dependency graph of the assets, and for now it only receives the typed loading
	// callbacks which ParserInterface forwards from the BaseParser and prints every event from them.
	struct AssetLoadingParser : public Parser
	{
		struct Config
		{
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		explicit AssetLoadingParser(Config config = {});
		AssetLoadingParser(AssetLoadingParser const&) = delete;
		AssetLoadingParser(AssetLoadingParser&&) = default;

		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		virtual bool PrintToLog(Potato::Log::LogPrinter& printer) override;

		virtual void OnLoadingAsyncState(DurationSec time, UEBabyPram::InsightParser::LoadingAsyncState state) override;
		virtual void OnPackageSummary(
			AsyncPackageID package,
			LinkerID linker,
			std::wstring_view name,
			std::uint32_t total_header_size,
			std::uint32_t import_count,
			std::uint32_t export_count,
			std::int32_t priority
		) override;
		virtual void OnLoadingLinkerState(LinkerID linker, UEBabyPram::InsightParser::LoadingLinkerState state) override;
		virtual void OnLoadingClassInfo(ClassInfoID class_info, std::wstring_view class_name) override;
		virtual void OnLoadingBatchState(BatchID batch_id, DurationSec time, std::uint64_t total_size, UEBabyPram::InsightParser::LoadingBatchState state) override;

	protected:

		std::pmr::synchronized_pool_resource resource;
		// Every callback appends one text line into the report, and PrintToLog writes the report into the
		// printer which the command line selected.
		std::pmr::wstring report;
	};
}
