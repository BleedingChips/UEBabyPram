module;

module UEBabyPramInsightParserEventSpecManager;

import UEBabyPramInsightParserCommon;
import std;
import Potato;

namespace UEBabyPram::InsightParser
{
	EventSpecManager::EventSpecManager(Config config)
		: need_file(config.need_file)
		, front_spec_blocks(config.resource)
		, back_spec_blocks(config.resource)
		, middle_spec_blocks(config.resource)
		, string_blocks(config.resource)
		, resource(config.resource)
	{
	}

	EventSpecManager::EventSpecManager(EventSpecManager&& other)
		: need_file(other.need_file)
		, front_spec_blocks(other.resource)
		, back_spec_blocks(other.resource)
		, middle_spec_blocks(other.resource)
		, string_blocks(other.resource)
		, resource(other.resource)
	{
		std::unique_lock lock(other.spec_mutex);

		front_spec_blocks = std::move(other.front_spec_blocks);
		front_begin_block = other.front_begin_block;
		back_spec_blocks = std::move(other.back_spec_blocks);
		back_begin_block = other.back_begin_block;
		middle_spec_blocks = std::move(other.middle_spec_blocks);
		string_blocks = std::move(other.string_blocks);
		current_block = other.current_block;
		current_block_count = other.current_block_count;
		other.current_block = nullptr;
		other.current_block_count = 0;
	}

	EventSpecManager::~EventSpecManager()
	{
		// Every block is owned by the manager, the storage of a block is freed to the resource which it was
		// allocated from. Every spec block lives in exactly one of the front array, the back array and the
		// middle map.
		for (auto block : front_spec_blocks)
		{
			resource->deallocate(block, sizeof(SpecBlock), alignof(SpecBlock));
		}
		for (auto& item : middle_spec_blocks)
		{
			resource->deallocate(item.second, sizeof(SpecBlock), alignof(SpecBlock));
		}
		for (auto block : back_spec_blocks)
		{
			resource->deallocate(block, sizeof(SpecBlock), alignof(SpecBlock));
		}
		for (auto block : string_blocks)
		{
			resource->deallocate(block, sizeof(StringBlock), alignof(StringBlock));
		}
	}

	auto EventSpecManager::StoreString(std::u8string_view string) -> std::u8string_view
	{
		if (string.empty())
		{
			return {};
		}

		// The characters of the string are UTF-8 already, so they are written into the blocks as they are.
		return WriteString(string);
	}

	auto EventSpecManager::StoreString(std::wstring_view string) -> std::u8string_view
	{
		if (string.empty())
		{
			return {};
		}

		// The wide characters are encoded into UTF-8 by a local buffer, and the UTF-8 string is stored by the rule of
		// the string which is UTF-8 already.
		std::array<char8_t, 1024> encoded_buffer;
		auto info = Potato::Encode::UnicodeEncoder<wchar_t, char8_t>::EncodeTo(
			std::span<wchar_t const>{ string.data(), string.size() },
			std::span<char8_t>{ encoded_buffer }
		);

		// The encoding stops when the buffer is full, so the characters which are encoded before that are stored, and
		// the characters of the string which do not fit into the buffer are cut off.
		return StoreString(std::u8string_view{ encoded_buffer.data(), info.target_space });
	}

	auto EventSpecManager::WriteString(std::u8string_view string) -> std::u8string_view
	{
		// The characters are written after the characters which are already written into the block which is being
		// written, when the room of the block is enough for them.
		if (current_block != nullptr)
		{
			auto room = string_block_capacity - current_block_count;
			if (string.size() <= room)
			{
				auto offset = current_block_count;
				std::copy(string.begin(), string.end(), current_block->characters.data() + offset);
				current_block_count += string.size();
				return std::u8string_view{ current_block->characters.data() + offset, string.size() };
			}
		}

		// The block is allocated for the string, and the block becomes the block which is being written. The
		// characters of a string are always a slice of one block, so the characters which do not fit into the new
		// block are cut off.
		auto block = static_cast<StringBlock*>(resource->allocate(sizeof(StringBlock), alignof(StringBlock)));
		std::construct_at(block);
		string_blocks.push_back(block);
		current_block = block;
		current_block_count = 0;

		auto size = std::min(string.size(), string_block_capacity);
		std::copy(string.begin(), string.begin() + size, block->characters.data());
		current_block_count = size;
		return std::u8string_view{ block->characters.data(), size };
	}

	auto EventSpecManager::FindSpecBlock(std::size_t block_index) const -> SpecBlock const*
	{
		// The front and the back sequences are ordered from their begin block index, so the block index is
		// found by its offset in the sequence.
		if (!front_spec_blocks.empty() && block_index >= front_begin_block)
		{
			std::size_t const offset = block_index - front_begin_block;
			if (offset < front_spec_blocks.size())
			{
				return front_spec_blocks[offset];
			}
		}

		if (!back_spec_blocks.empty() && block_index >= back_begin_block)
		{
			std::size_t const offset = block_index - back_begin_block;
			if (offset < back_spec_blocks.size())
			{
				return back_spec_blocks[offset];
			}
		}

		auto found = middle_spec_blocks.find(block_index);
		return found == middle_spec_blocks.end() ? nullptr : found->second;
	}

	auto EventSpecManager::FindSpecBlock(std::size_t block_index) -> SpecBlock*
	{
		return const_cast<SpecBlock*>(std::as_const(*this).FindSpecBlock(block_index));
	}

	auto EventSpecManager::CreateSpecBlock(std::size_t block_index) -> SpecBlock*
	{
		auto block = static_cast<SpecBlock*>(resource->allocate(sizeof(SpecBlock), alignof(SpecBlock)));
		std::construct_at(block);

		// Collect every stored block together with the new one, ordered by the block index. The front array holds
		// the first contiguous sequence, the back array holds the last contiguous sequence, and the blocks between
		// the two sequences are kept in the map, which is the middle part of the storage.
		std::pmr::vector<std::pair<std::size_t, SpecBlock*>> all_blocks(resource);
		all_blocks.reserve(
			front_spec_blocks.size() + back_spec_blocks.size() + middle_spec_blocks.size() + 1
		);

		for (std::size_t index = 0; index < front_spec_blocks.size(); ++index)
		{
			all_blocks.emplace_back(front_begin_block + index, front_spec_blocks[index]);
		}
		for (std::size_t index = 0; index < back_spec_blocks.size(); ++index)
		{
			all_blocks.emplace_back(back_begin_block + index, back_spec_blocks[index]);
		}
		for (auto& item : middle_spec_blocks)
		{
			all_blocks.emplace_back(item.first, item.second);
		}
		all_blocks.emplace_back(block_index, block);

		std::sort(
			all_blocks.begin(),
			all_blocks.end(),
			[](auto const& left, auto const& right) {
				return left.first < right.first;
			}
		);

		front_spec_blocks.clear();
		back_spec_blocks.clear();
		middle_spec_blocks.clear();

		std::size_t const first_block_index = all_blocks.front().first;
		std::size_t front_count = 1;
		while (
			front_count < all_blocks.size()
			&& all_blocks[front_count].first == first_block_index + front_count
			)
		{
			++front_count;
		}

		front_begin_block = first_block_index;
		front_spec_blocks.reserve(front_count);
		for (std::size_t index = 0; index < front_count; ++index)
		{
			front_spec_blocks.push_back(all_blocks[index].second);
		}

		// When only one contiguous sequence exists, every block is in the front array and the back array and the
		// map are empty.
		if (front_count < all_blocks.size())
		{
			std::size_t back_begin_index = all_blocks.size() - 1;
			while (
				back_begin_index > front_count
				&& all_blocks[back_begin_index - 1].first + 1 == all_blocks[back_begin_index].first
				)
			{
				--back_begin_index;
			}

			back_begin_block = all_blocks[back_begin_index].first;
			back_spec_blocks.reserve(all_blocks.size() - back_begin_index);
			for (std::size_t index = back_begin_index; index < all_blocks.size(); ++index)
			{
				back_spec_blocks.push_back(all_blocks[index].second);
			}

			for (std::size_t index = front_count; index < back_begin_index; ++index)
			{
				middle_spec_blocks.emplace(all_blocks[index].first, all_blocks[index].second);
			}
		}

		return FindSpecBlock(block_index);
	}

	bool EventSpecManager::AllocateEventSpec(EventID id, EventSpecView*& spec)
	{
		spec = nullptr;

		if (!id)
		{
			return false;
		}

		std::size_t const block_index = static_cast<std::size_t>(id.id) / spec_block_capacity;
		SpecBlock* block = FindSpecBlock(block_index);
		if (block == nullptr)
		{
			block = CreateSpecBlock(block_index);
			if (block == nullptr)
			{
				return false;
			}
		}

		auto& ref = block->specs[static_cast<std::size_t>(id.id) % spec_block_capacity];
		if (ref.id)
		{
			// The id is already stored, so the strings which are stored with it are kept.
			return false;
		}

		ref.id = id;
		spec = &ref;
		return true;
	}

	bool EventSpecManager::AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line)
	{
		std::unique_lock lock(spec_mutex);

		// The strings of the spec are only stored when the id is added for the first time.
		EventSpecView* ref = nullptr;
		if (!AllocateEventSpec(id, ref))
		{
			return false;
		}

		// The name and the file of the spec are written into the blocks of the strings as they are, the wide
		// characters are encoded into UTF-8 while they are written. The events of the CPU scope logger have no
		// source location, so their file and line are not stored.
		ref->name_view = StoreString(event_name);
		if (need_file && id.id <= std::numeric_limits<std::uint32_t>::max() / 2)
		{
			ref->line = line;
			ref->file_view = StoreString(file);
		}
		return true;
	}

	bool EventSpecManager::AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line)
	{
		std::unique_lock lock(spec_mutex);

		// The strings of the spec are only stored when the id is added for the first time.
		EventSpecView* ref = nullptr;
		if (!AllocateEventSpec(id, ref))
		{
			return false;
		}

		if (need_file && id.id <= std::numeric_limits<std::uint32_t>::max() / 2)
		{
			ref->line = line;
		}

		// The name of the event of the CPU scope logger is already UTF-8, so it is written into the blocks of the
		// strings without any conversion.
		ref->name_view = StoreString(event_name);
		if (need_file && id.id <= std::numeric_limits<std::uint32_t>::max() / 2)
		{
			ref->file_view = StoreString(file);
		}
		return true;
	}

	auto EventSpecManager::GetEventSpec(EventID id) const -> EventSpecView
	{
		std::shared_lock lock(spec_mutex);

		if (id)
		{
			// The spec of the id is the slot of it inside the block, and a spec which is not assigned carries no
			// id, so the empty spec of an event which is not stored is not returned.
			std::size_t const block_index = static_cast<std::size_t>(id.id) / spec_block_capacity;
			if (auto block = FindSpecBlock(block_index); block != nullptr)
			{
				auto const& ref = block->specs[static_cast<std::size_t>(id.id) % spec_block_capacity];
				if (ref.id)
				{
					return ref;
				}
			}
		}
		return {};
	}
}
