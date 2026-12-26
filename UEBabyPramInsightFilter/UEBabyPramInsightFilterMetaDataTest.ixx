module;

export module UEBabyPramInsightFilterMetaDataTest;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserMetaDataLayout;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace UEBabyPram::InsightParser;
}

export namespace UEBabyPram::InsightFilter
{
	// A test parser which only asks for the metadata spec descriptions of the CPU profiler, stores them in the
	// MetaDataLayout and prints all of the entries which every stored layout carries: the name, the name format,
	// the format and every field name. It also prints every metadata record which OnMetaData receives, the
	// name and format of the layout of its EventID, and every field with its value.
	struct MetaDataTestParser : public Parser
	{
		struct Config
		{
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		explicit MetaDataTestParser(Config config = {});
		MetaDataTestParser(MetaDataTestParser const&) = delete;
		MetaDataTestParser(MetaDataTestParser&&) = default;

		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		virtual void OnMetaDataSpecDiscoved(EventID event_id, MetaDataLayoutWrapper wrapper) override;
		virtual void OnMetaData(EventID event_id, std::uint32_t meta_data_id, MetaDataWrapper wrapper, ThreadID thread_id) override;
		bool PrintToLog(Potato::Log::LogPrinter& printer) override;

	protected:

		std::pmr::unsynchronized_pool_resource resource;
		MetaDataLayout metadata_layout;
		// Every OnMetaData callback appends its lines into this report, which PrintToLog writes out.
		std::pmr::wstring metadata_report;
	};
}
