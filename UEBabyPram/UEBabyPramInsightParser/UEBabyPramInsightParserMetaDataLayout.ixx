module;

export module UEBabyPramInsightParserMetaDataLayout;

import UEBabyPramInsightParser;
import Potato;
import std;

export namespace UEBabyPram::InsightParser
{
	// The metadata layouts which the parser receives from the metadata spec callbacks. Every event id maps to one
	// layout, and the layout keeps the metadata space entries in the order in which they were enumerated. The strings
	// are converted directly from wchar_t to UTF-8 and stored in blocks of 4096 UTF-8 characters; a string which does
	// not fit into the remaining space of the current block starts a new block.
	class MetaDataLayout
	{
	public:
		using EventID = UEBabyPram::InsightParser::EventID;
		using Wrapper = UEBabyPram::InsightParser::MetaDataLayoutWrapper;
		using MetaDataSpaceType = UEBabyPram::InsightParser::MetaDataSpaceType;

		static constexpr std::size_t block_character_count = 4096;

		struct Entry
		{
			MetaDataSpaceType type = MetaDataSpaceType::Name;
			std::u8string_view text;
		};

		struct Layout
		{
			std::vector<Entry> entries;
		};

		MetaDataLayout() = default;
		MetaDataLayout(MetaDataLayout const&) = delete;
		MetaDataLayout& operator=(MetaDataLayout const&) = delete;
		MetaDataLayout(MetaDataLayout&&) noexcept = default;
		MetaDataLayout& operator=(MetaDataLayout&&) noexcept = default;

		bool Add(EventID event_id, Wrapper wrapper);
		Layout const* Find(EventID event_id) const;
		std::span<EventID const> GetEventIDs() const { return event_ids; }
		std::size_t GetBlockCount() const { return blocks.size(); }

		enum class FormatState : std::uint8_t
		{
			Done,
			NotEnoughSpace,
			InvalidFormat,
			NoRequiredEventId,
			UnknowError
		};

		struct FormatResult
		{
			FormatState state = FormatState::UnknowError;

			// Done Means Used Size, NotEnoughSpace Means Required Size.
			std::size_t size = 0;
			operator bool() const { return state == FormatState::Done; }
		};;

		FormatResult TryFormtToString(EventID id, MetaDataWrapper wrapper, std::span<char8_t> out_string) const;

	private:
		struct Block
		{
			explicit Block(std::size_t capacity)
				: data(std::make_unique<char8_t[]>(capacity)), capacity(capacity) {}

			std::unique_ptr<char8_t[]> data;
			std::size_t capacity = 0;
			std::size_t used = 0;
		};

		std::u8string_view StoreString(std::wstring_view text);

		std::vector<std::unique_ptr<Block>> blocks;
		std::unordered_map<EventID, Layout> layouts;
		std::vector<EventID> event_ids;
	};


}
