module;

module UEBabyPramInsightFilterMetaDataTest;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightParser;
import UEBabyPramInsightFilterMetaDataLayout;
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
	{
	}

	bool MetaDataTestParser::IsParserRequired(ParserRequireFlag flag) const
	{
		return flag == ParserRequireFlag::META_DATA;
	}

	void MetaDataTestParser::OnMetaDataSpecDiscoved(EventID event_id, MetaDataLayoutWrapper wrapper)
	{
		metadata_layout.Add(event_id, wrapper);
	}

	bool MetaDataTestParser::PrintToLog(Potato::Log::LogPrinter& printer)
	{
		std::pmr::wstring report(&resource);
		MetaDataTestReportPrinter report_printer{ report };
		for (EventID event_id : metadata_layout.GetEventIDs())
		{
			Potato::Log::LogTo<L"    [MetaDataSpace] EventID:<{}>">(report_printer, event_id.id);

			MetaDataLayout::Layout const* layout = metadata_layout.Find(event_id);
			if (layout == nullptr)
			{
				continue;
			}

			for (auto const& entry : layout->entries)
			{
				std::wstring_view type_name;
				switch (entry.type)
				{
				case MetaDataLayout::MetaDataSpaceType::Name:
					type_name = L"Name";
					break;
				case MetaDataLayout::MetaDataSpaceType::NameFormat:
					type_name = L"NameFormat";
					break;
				case MetaDataLayout::MetaDataSpaceType::Format:
					type_name = L"Format";
					break;
				case MetaDataLayout::MetaDataSpaceType::Field:
					type_name = L"Field";
					break;
				}

				std::wstring text;
				Potato::Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(
					entry.text,
					std::back_inserter(text)
				);
				Potato::Log::LogTo<L"        {}:<{}>">(report_printer, type_name, std::wstring_view{ text });
			}
		}

		OutputLog<L"MetaDataTestParser Output:">(printer);
		OutputLog<L"{}">(printer, std::wstring_view{ report });
		return true;
	}
}
