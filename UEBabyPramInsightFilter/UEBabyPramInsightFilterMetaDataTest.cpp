module;

module UEBabyPramInsightFilterMetaDataTest;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserMetaDataLayout;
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

		std::wstring_view MetaDataFormatName(MetaDataFormat format)
		{
			switch (format)
			{
			case MetaDataFormat::CborData:
				return L"CborData";
			case MetaDataFormat::EventData:
				return L"EventData";
			default:
				return L"Unknown";
			}
		}

		std::wstring_view MetaDataValueTypeName(MetaDataValueType type)
		{
			switch (type)
			{
			case MetaDataValueType::Int64:
				return L"Int64";
			case MetaDataValueType::UInt64:
				return L"UInt64";
			case MetaDataValueType::Double:
				return L"Double";
			case MetaDataValueType::WideString:
				return L"WideString";
			case MetaDataValueType::Bool:
				return L"Bool";
			case MetaDataValueType::UnSupport:
				return L"UnSupport";
			default:
				return L"Unknown";
			}
		}

		void AppendMetaDataValue(std::wstring& text, MetaDataValueWrapper const& value)
		{
			bool first = true;
			auto separate = [&]() {
				if (!first)
				{
					text += L", ";
				}
				first = false;
			};

			switch (value.value_type)
			{
			case MetaDataValueType::Int64:
				for (std::int64_t item : value.AsInt64())
				{
					separate();
					text += std::format(L"{}", item);
				}
				break;
			case MetaDataValueType::UInt64:
				for (std::uint64_t item : value.AsUInt64())
				{
					separate();
					text += std::format(L"{}", item);
				}
				break;
			case MetaDataValueType::Double:
				for (double item : value.AsDouble())
				{
					separate();
					text += std::format(L"{}", item);
				}
				break;
			case MetaDataValueType::WideString:
			{
				std::span<wchar_t const> string = value.AsString();
				separate();
				text.append(string.data(), string.size());
				break;
			}
			case MetaDataValueType::Bool:
				for (bool item : value.AsBool())
				{
					separate();
					text += item ? L"true" : L"false";
				}
				break;
			case MetaDataValueType::UnSupport:
				separate();
				text += L"<UnSupport>";
				break;
			}

			if (first)
			{
				text += L"<Empty>";
			}
		}

		std::wstring WideText(std::u8string_view text)
		{
			std::wstring result;
			Potato::Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(
				text,
				std::back_inserter(result)
			);
			return result;
		}

		std::wstring FindLayoutEntry(MetaDataLayout::Layout const* layout, MetaDataSpaceType type)
		{
			if (layout == nullptr)
			{
				return L"NoLayout";
			}

			for (auto const& entry : layout->entries)
			{
				if (entry.type == type)
				{
					return WideText(entry.text);
				}
			}

			return L"NotFound";
		}
	}

	MetaDataTestParser::MetaDataTestParser(Config config)
		: resource(InsightParser::DefaultPoolOptions, config.resource)
		, metadata_report(&resource)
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

	void MetaDataTestParser::OnMetaData(EventID event_id, std::uint32_t meta_data_id, MetaDataWrapper wrapper, ThreadID thread_id)
	{
		MetaDataLayout::Layout const* layout = metadata_layout.Find(event_id);
		std::wstring const layout_name = FindLayoutEntry(layout, MetaDataSpaceType::Name);
		std::wstring const layout_format = FindLayoutEntry(layout, MetaDataSpaceType::Format);

		MetaDataTestReportPrinter report_printer{ metadata_report };
		Potato::Log::LogTo<L"    [MetaData] EventID:<{}> Name:<{}> Format:<{}> MetaDataID:<{}> ThreadID:<{}> DataFormat:<{}>">(
			report_printer,
			event_id.id,
			std::wstring_view{ layout_name },
			std::wstring_view{ layout_format },
			meta_data_id,
			thread_id.id,
			MetaDataFormatName(wrapper.FormatType())
		);

		bool const enumerated = wrapper.ForeachValue(
			[&report_printer](std::size_t index, std::u8string_view name, MetaDataValueWrapper value) {
				std::wstring name_text = WideText(name);

				std::wstring value_text;
				AppendMetaDataValue(value_text, value);

				Potato::Log::LogTo<L"        [{}] {}<{}>: <{}>">(
					report_printer,
					index,
					std::wstring_view{ name_text },
					MetaDataValueTypeName(value.value_type),
					std::wstring_view{ value_text }
				);
				return true;
			}
		);

		if (!enumerated)
		{
			Potato::Log::LogTo<L"        <Unable to enumerate the metadata values>">(report_printer);
		}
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
		OutputLog<L"MetaDataTestParser MetaData Output:">(printer);
		OutputLog<L"{}">(printer, std::wstring_view{ metadata_report });
		return true;
	}
}
