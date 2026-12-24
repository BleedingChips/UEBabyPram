module;

export module UEBabyPramInsightFilterMetaDataTest;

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
	// A test parser which only asks for the metadata space descriptions of the CPU profiler and prints all of the
	// entries which the metadata layout carries: the name, the name format, the format and every field name.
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
		virtual void OnMetaDataSpaceDiscoved(EventID event_id, MetaDataLayoutWrapper wrapper) override;
		bool PrintToLog(Potato::Log::LogPrinter& printer) override;

	protected:

		std::pmr::unsynchronized_pool_resource resource;
		std::pmr::wstring report;
	};
}
