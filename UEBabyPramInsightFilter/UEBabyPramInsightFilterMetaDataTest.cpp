module;

module UEBabyPramInsightFilterMetaDataTest;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace InsightParser;

	namespace
	{
		struct MetaDataTestReportPrinter : public Potato::Log::LogPrinter
		{
			explicit MetaDataTestReportPrinter(std::pmr::wstring& in_report)
				: report(in_report) {}

			virtual void Print(
				Potato::Log::FormatedSystemTime,
				Potato::Log::LogLevel,
				std::pmr::wstring const& message
			) override
			{
				report += message;
			}

			virtual void AddLogPrinterRef() const override {}
			virtual void SubLogPrinterRef() const override {}

			std::pmr::wstring& report;
		};
	}

	MetaDataTestParser::MetaDataTestParser(Config config)
		: resource(InsightParser::DefaultPoolOptions, config.resource)
		, report(&resource)
	{
	}

	bool MetaDataTestParser::IsParserRequired(ParserRequireFlag flag) const
	{
		return flag == ParserRequireFlag::META_DATA;
	}

	void MetaDataTestParser::OnMetaDataSpaceDiscoved(EventID event_id, MetaDataLayoutWrapper wrapper)
	{
		MetaDataTestReportPrinter printer{ report };
		Potato::Log::LogTo<L"    [MetaDataSpace] EventID:<{}>">(printer, event_id.id);

		if (!wrapper)
		{
			Potato::Log::LogTo<L"        <No Layout>">(printer);
			return;
		}

		bool const enumerated = wrapper.Enum([&](std::wstring_view text, MetaDataLayoutWrapper::MetaDataSpaceType type) {
			std::wstring_view type_name;
			switch (type)
			{
			case MetaDataLayoutWrapper::MetaDataSpaceType::Name:
				type_name = L"Name";
				break;
			case MetaDataLayoutWrapper::MetaDataSpaceType::NameFormat:
				type_name = L"NameFormat";
				break;
			case MetaDataLayoutWrapper::MetaDataSpaceType::Format:
				type_name = L"Format";
				break;
			case MetaDataLayoutWrapper::MetaDataSpaceType::Field:
				type_name = L"Field";
				break;
			}

			Potato::Log::LogTo<L"        {}:<{}>">(printer, type_name, text);
		});

		if (!enumerated)
		{
			Potato::Log::LogTo<L"        <Failed To Enumerate>">(printer);
		}
	}

	bool MetaDataTestParser::PrintToLog(Potato::Log::LogPrinter& printer)
	{
		OutputLog<L"MetaDataTestParser Output:">(printer);
		OutputLog<L"{}">(printer, std::wstring_view{ report });
		return true;
	}
}
