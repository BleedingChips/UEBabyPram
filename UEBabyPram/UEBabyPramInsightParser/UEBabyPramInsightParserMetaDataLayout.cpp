module;

module UEBabyPramInsightParserMetaDataLayout;

import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightParser
{
	bool MetaDataLayout::Add(EventID event_id, Wrapper wrapper)
	{
		if (!wrapper)
		{
			return false;
		}

		auto found = layouts.find(event_id);
		bool const is_new = found == layouts.end();
		Layout* layout = nullptr;
		if (is_new)
		{
			event_ids.push_back(event_id);
			layout = &layouts.emplace(event_id, Layout{}).first->second;
		}
		else {
			layout = &found->second;
			layout->entries.clear();
		}

		bool const enumerated = wrapper.Enum([this, layout](std::wstring_view text, MetaDataSpaceType type) {
			layout->entries.push_back(Entry{ type, StoreString(text) });
		});

		if (!enumerated)
		{
			if (is_new)
			{
				layouts.erase(event_id);
				event_ids.pop_back();
			}
			else {
				layout->entries.clear();
			}
			return false;
		}

		return true;
	}

	MetaDataLayout::Layout const* MetaDataLayout::Find(EventID event_id) const
	{
		auto found = layouts.find(event_id);
		return found == layouts.end() ? nullptr : &found->second;
	}

	std::u8string_view MetaDataLayout::StoreString(std::wstring_view text)
	{
		if (text.empty())
		{
			return {};
		}

		auto const statistics = Potato::Encode::UnicodeEncoder<wchar_t, char8_t>::Statistics(text);
		std::size_t const required_character_count = statistics.target_space;
		if (required_character_count == 0)
		{
			return {};
		}

		if (
			blocks.empty()
			|| blocks.back()->used + required_character_count > blocks.back()->capacity
			)
		{
			// The ordinary block carries 4096 UTF-8 characters. A string which is longer than that (which the
			// metadata layouts of the real traces do not carry) gets a dedicated block instead of being split.
			std::size_t const capacity = std::max(block_character_count, required_character_count);
			blocks.push_back(std::make_unique<Block>(capacity));
		}

		Block& block = *blocks.back();
		char8_t* const target = block.data.get() + block.used;
		auto const encoded = Potato::Encode::UnicodeEncoder<wchar_t, char8_t>::EncodeTo(
			std::span<wchar_t const>{ text.data(), text.size() },
			std::span<char8_t>{ target, required_character_count }
		);
		if (encoded.target_space == 0)
		{
			return {};
		}

		block.used += encoded.target_space;
		return std::u8string_view{ target, encoded.target_space };
	}

	MetaDataLayout::FormatResult MetaDataLayout::TryFormtToString(EventID event_id, MetaDataWrapper wrapper, std::span<char8_t> out_string) const
	{
		auto layout = Find(event_id);
		if (layout != nullptr)
		{
			//if(wrapper)
		}
		return {};
	}
}
