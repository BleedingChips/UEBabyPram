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
	// the format and every field name. It also stores every metadata record which OnMetaData receives as CBOR and
	// prints it in PrintToLog: the EventID name and format, every field with its value, and the metadata string
	// formatted with the layout Format.
	struct MetaDataTestParser : public Parser, public DefaultThreadTimeLineReceiver
	{
		struct Config
		{
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		struct StoredMetaDataRecord
		{
			explicit StoredMetaDataRecord(std::pmr::memory_resource* resource)
				: event_name(resource)
				, data(resource)
			{
			}

			EventID event_id;
			std::uint32_t meta_data_id = 0;
			ThreadID thread_id;
			MetaDataFormat source_format = MetaDataFormat::CborData;
			std::pmr::wstring event_name;
			std::pmr::vector<std::uint8_t> data;
			bool serialized = false;
		};

		explicit MetaDataTestParser(Config config = {});
		MetaDataTestParser(MetaDataTestParser const&) = delete;
		MetaDataTestParser(MetaDataTestParser&&) = default;

		virtual bool IsParserRequired(ParserRequireFlag flag) const override;
		virtual std::unique_ptr<ThreadTimeLineInterface> CreateThreadTimeLine(ThreadID thread_id) override;
		virtual void OnCPUStackTree(ThreadCPUEvent& event) override;
		virtual void OnMetaDataSpecDiscoved(EventID event_id, MetaDataLayoutWrapper wrapper) override;
		virtual void OnCPUScopeEventDiscovered(EventID event_id, std::u8string_view event_name) override;
		virtual void OnMetaData(EventID event_id, std::uint32_t meta_data_id, MetaDataWrapper wrapper, ThreadID thread_id) override;
		virtual void OnMetaData(
			ThreadID thread_id,
			EventID event_id,
			std::uint32_t meta_data_id,
			MetaDataFormat format,
			std::uint8_t const* meta_data,
			std::size_t meta_data_len
		) override;
		bool PrintToLog(Potato::Log::LogPrinter& printer) override;

	protected:

		std::pmr::unsynchronized_pool_resource resource;
		MetaDataLayout metadata_layout;
		// The metadata records are serialized into the vectors of the stored records in OnMetaData, and PrintToLog
		// builds the metadata report out of them.
		std::pmr::vector<StoredMetaDataRecord> stored_metadata;
		// The names which the CPU scope logger reports for the EventIDs.
		std::pmr::unordered_map<EventID, std::pmr::wstring> event_names;
		// The report which PrintToLog writes out after the layouts.
		std::pmr::wstring metadata_report;
	};
}
