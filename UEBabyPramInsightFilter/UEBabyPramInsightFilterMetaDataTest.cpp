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
			case MetaDataValueType::ByteString:
				return L"ByteString";
			case MetaDataValueType::Bool:
				return L"Bool";
			case MetaDataValueType::None:
				return L"None";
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
			case MetaDataValueType::ByteString:
			{
				std::span<std::uint8_t const> const bytes = value.AsByteString();
				separate();
				if (!bytes.empty())
				{
					Potato::Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(
						std::u8string_view{
							reinterpret_cast<char8_t const*>(bytes.data()),
							bytes.size()
						},
						std::back_inserter(text)
					);
				}
				break;
			}
			case MetaDataValueType::Bool:
				for (bool item : value.AsBool())
				{
					separate();
					text += item ? L"true" : L"false";
				}
				break;
			case MetaDataValueType::None:
				separate();
				text += L"<None>";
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
					return std::wstring{ entry.text };
				}
			}

			return L"NotFound";
		}

		std::wstring_view MetaDataFormatStateName(MetaDataLayout::FormatState state)
		{
			switch (state)
			{
			case MetaDataLayout::FormatState::Done:
				return L"Done";
			case MetaDataLayout::FormatState::NotEnoughSpace:
				return L"NotEnoughSpace";
			case MetaDataLayout::FormatState::InvalidFormat:
				return L"InvalidFormat";
			case MetaDataLayout::FormatState::NoRequiredEventId:
				return L"NoRequiredEventId";
			default:
				return L"UnknowError";
			}
		}

		// Format a metadata record with the layout of its event id. The small buffer covers the ordinary formats;
		// an output which is larger than that is reported as NotEnoughSpace.
		std::pair<MetaDataLayout::FormatState, std::wstring> FormatMetaData(
			MetaDataLayout const& layout,
			EventID event_id,
			MetaDataWrapper wrapper,
			std::pmr::memory_resource* resource
		)
		{
			std::array<wchar_t, 256> buffer;
			MetaDataLayout::FormatResult result = layout.TryFormtToString(event_id, wrapper, buffer, resource);
			if (result)
			{
				return { result.state, std::wstring{ buffer.data(), result.size } };
			}
			return { result.state, {} };
		}

		void AppendStoredMetaDataRecord(
			MetaDataTestReportPrinter& report_printer,
			MetaDataLayout const& metadata_layout,
			MetaDataTestParser::StoredMetaDataRecord const& record,
			std::pmr::memory_resource* resource
		)
		{
			MetaDataLayout::Layout const* const layout = metadata_layout.Find(record.event_id);
			std::wstring const layout_format = FindLayoutEntry(layout, MetaDataSpaceType::Format);

			Potato::Log::LogTo<L"    [MetaData] EventID:<{}> Name:<{}> Format:<{}> MetaDataID:<{}> ThreadID:<{}> DataFormat:<{}>">(
				report_printer,
				record.event_id.id,
				std::wstring_view{ record.event_name },
				std::wstring_view{ layout_format },
				record.meta_data_id,
				record.thread_id.id,
				MetaDataFormatName(record.source_format)
			);

			if (!record.serialized)
			{
				Potato::Log::LogTo<L"        <Unable to serialize the metadata data>">(report_printer);
				return;
			}

			MetaDataWrapper wrapper{ MetaDataFormat::CborData, record.data.data(), record.data.size() };
			auto const [format_state, formatted_text] = FormatMetaData(metadata_layout, record.event_id, wrapper, resource);

			std::wstring no_layout_text;
			bool first_no_layout_value = true;
			bool const enumerated = wrapper.ForeachValue(
				[&report_printer, &no_layout_text, &first_no_layout_value, layout](
					std::span<std::uint32_t const> stack,
					MetaDataValueWrapper key,
					MetaDataValueWrapper value
				) {
					if (value.value_type == MetaDataValueType::None)
					{
						return true;
					}

					std::wstring stack_text;
					for (std::size_t stack_index = 0; stack_index < stack.size(); ++stack_index)
					{
						if (stack_index != 0)
						{
							stack_text += L"/";
						}
						stack_text += std::format(L"{}", stack[stack_index]);
					}

					std::wstring key_text;
					AppendMetaDataValue(key_text, key);

					std::wstring value_text;
					AppendMetaDataValue(value_text, value);

					if (layout == nullptr)
					{
						if (!first_no_layout_value)
						{
							no_layout_text += L", ";
						}
						if (key.value_type != MetaDataValueType::None &&
							key.value_type != MetaDataValueType::UnSupport)
						{
							no_layout_text += key_text;
							no_layout_text += L"=";
						}
						no_layout_text += value_text;
						first_no_layout_value = false;
					}

					if (key.value_type == MetaDataValueType::None)
					{
						Potato::Log::LogTo<L"        [{}] <{}>: <{}>">(
							report_printer,
							std::wstring_view{ stack_text },
							MetaDataValueTypeName(value.value_type),
							std::wstring_view{ value_text }
						);
					}
					else
					{
						Potato::Log::LogTo<L"        [{}] Key<{}>:<{}> <{}>: <{}>">(
							report_printer,
							std::wstring_view{ stack_text },
							MetaDataValueTypeName(key.value_type),
							std::wstring_view{ key_text },
							MetaDataValueTypeName(value.value_type),
							std::wstring_view{ value_text }
						);
					}
					return true;
				}
			);

			if (!enumerated)
			{
				Potato::Log::LogTo<L"        <Unable to enumerate the metadata values>">(report_printer);
			}

			if (layout == nullptr)
			{
				if (first_no_layout_value)
				{
					no_layout_text = L"<Empty>";
				}
				Potato::Log::LogTo<L"        Formatted:<{}>">(
					report_printer,
					std::wstring_view{ no_layout_text }
				);
			}
			else if (format_state == MetaDataLayout::FormatState::Done)
			{
				Potato::Log::LogTo<L"        Formatted:<{}>">(
					report_printer,
					std::wstring_view{ formatted_text }
				);
			}
			else
			{
				Potato::Log::LogTo<L"        Formatted:<{}>">(
					report_printer,
					MetaDataFormatStateName(format_state)
				);
			}
		}
	}

	MetaDataTestParser::MetaDataTestParser(Config config)
		: resource(InsightParser::DefaultPoolOptions, config.resource)
		, stored_metadata(&resource)
		, event_names(&resource)
		, metadata_report(&resource)
	{
	}

	bool MetaDataTestParser::IsParserRequired(ParserRequireFlag flag) const
	{
		return flag == ParserRequireFlag::META_DATA;
	}

	std::unique_ptr<ThreadTimeLineInterface> MetaDataTestParser::CreateThreadTimeLine(ThreadID thread_id)
	{
		return std::make_unique<DefaultThreadTimeLine>(thread_id, *this);
	}

	void MetaDataTestParser::OnCPUStackTree(ThreadCPUEvent& event)
	{
	}

	void MetaDataTestParser::OnMetaDataSpecDiscoved(EventID event_id, MetaDataLayoutWrapper wrapper)
	{
		metadata_layout.Add(event_id, wrapper);
	}

	void MetaDataTestParser::OnCPUScopeEventDiscovered(EventID event_id, std::u8string_view event_name)
	{
		auto result = event_names.try_emplace(event_id);
		if (result.second)
		{
			Potato::Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(
				event_name,
				std::back_inserter(result.first->second)
			);
		}
	}

	void MetaDataTestParser::OnMetaData(
		ThreadID thread_id,
		EventID event_id,
		std::uint32_t meta_data_id,
		MetaDataFormat format,
		std::uint8_t const* meta_data,
		std::size_t meta_data_len
	)
	{
		OnMetaData(event_id, meta_data_id, MetaDataWrapper{ format, meta_data, meta_data_len }, thread_id);
	}

	void MetaDataTestParser::OnMetaData(EventID event_id, std::uint32_t meta_data_id, MetaDataWrapper wrapper, ThreadID thread_id)
	{
		MetaDataLayout::Layout const* layout = metadata_layout.Find(event_id);
		std::wstring event_name = FindLayoutEntry(layout, MetaDataSpaceType::Name);
		if (layout == nullptr || event_name == L"NoLayout" || event_name.empty())
		{
			auto found = event_names.find(event_id);
			if (found != event_names.end() && !found->second.empty())
			{
				event_name = found->second;
			}
		}

		StoredMetaDataRecord& record = stored_metadata.emplace_back(&resource);
		record.event_id = event_id;
		record.meta_data_id = meta_data_id;
		record.thread_id = thread_id;
		record.source_format = wrapper.FormatType();
		record.event_name.assign(event_name.data(), event_name.size());
		record.serialized = wrapper.Serialize(
			nullptr,
			nullptr,
			[](void* Object, uint8 const* data_ptr, uint32 data_len) {
				auto& record = *static_cast<MetaDataTestParser::StoredMetaDataRecord*>(Object);
				if (data_ptr != nullptr && data_len != 0)
				{
					record.data.assign(data_ptr, data_ptr + data_len);
				}
			},
			&record
		);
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

				Potato::Log::LogTo<L"        {}:<{}>">(report_printer, type_name, entry.text);
			}
		}

		metadata_report.clear();
		MetaDataTestReportPrinter metadata_report_printer{ metadata_report };
		for (StoredMetaDataRecord const& record : stored_metadata)
		{
			AppendStoredMetaDataRecord(metadata_report_printer, metadata_layout, record, &resource);
		}

		OutputLog<L"MetaDataTestParser Output:">(printer);
		OutputLog<L"{}">(printer, std::wstring_view{ report });
		OutputLog<L"MetaDataTestParser MetaData Output:">(printer);
		OutputLog<L"{}">(printer, std::wstring_view{ metadata_report });
		return true;
	}
}
