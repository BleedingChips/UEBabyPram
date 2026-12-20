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

		virtual void StartAsyncLoading(DurationSec time) override;
		virtual void SuspendAsyncLoading(DurationSec time) override;
		virtual void ResumeAsyncLoading(DurationSec time) override;
		virtual void OnPackageSummary(
			AsyncPackageID package,
			LinkerID linker,
			std::u8string_view name_18,
			std::wstring_view name_32,
			std::uint32_t total_header_size,
			std::uint32_t import_count,
			std::uint32_t export_count,
			std::int32_t priority
		) override;
		virtual void OnNewLinker(LinkerID linker) override;
		virtual void OnDestoryLinker(LinkerID linker) override;
		virtual void OnClassInfo(ClassInfoID class_info, std::u8string_view class_name, std::wstring_view class_name_32) override;
		virtual void OnBatchIssued(BatchID batch_id, DurationSec time) override;
		virtual void OnBatchResolved(BatchID batch_id, DurationSec time, std::uint64_t total_size) override;

	protected:

		std::pmr::synchronized_pool_resource resource;
		// Every callback appends one text line into the report, and PrintToLog writes the report into the
		// printer which the command line selected.
		std::pmr::wstring report;
	};
}
