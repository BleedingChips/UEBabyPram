module UEBabyPramInsightParserEventSpecManager;

import UEBabyPramInsightParserCommon;
import std;
import Potato;

namespace UEBabyPram::InsightParser
{
	SubEventSpecManager::SubEventSpecManager(Config config)
		: need_file(config.need_file)
		, sequential_spec_blocks(config.resource)
		, random_spec_blocks(config.resource)
		, string_blocks(config.resource)
		, resource(config.resource)
	{
	}

	SubEventSpecManager::~SubEventSpecManager()
	{
		// The blocks are owned by the manager, the storage of a block is freed to the resource which it was
		// allocated from.
		for (auto block : string_blocks)
		{
			resource->deallocate(block, sizeof(StringBlock), alignof(StringBlock));
		}

		for (auto block : sequential_spec_blocks)
		{
			resource->deallocate(block, sizeof(SpecBlock), alignof(SpecBlock));
		}

		for (auto& block : random_spec_blocks)
		{
			resource->deallocate(block.block, sizeof(SpecBlock), alignof(SpecBlock));
		}
	}

	auto SubEventSpecManager::StoreString(std::u8string_view string) -> std::u8string_view
	{
		if (string.empty())
		{
			return {};
		}

		// The characters of the string are UTF-8 already, so they are written into the blocks as they are.
		return WriteString(string);
	}

	auto SubEventSpecManager::StoreString(std::wstring_view string) -> std::u8string_view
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

	auto SubEventSpecManager::WriteString(std::u8string_view string) -> std::u8string_view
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

	auto SubEventSpecManager::FindSpecBlock(std::size_t index) -> SpecBlock*
	{
		return const_cast<SpecBlock*>(std::as_const(*this).FindSpecBlock(index));
	}

	auto SubEventSpecManager::FindSpecBlock(std::size_t index) const -> SpecBlock const*
	{
		// The blocks of the sequential queue begin at 0 and they are next to each other, so the block of the index
		// is the index divided by the capacity of a block.
		auto block_index = index / spec_block_capacity;
		if (block_index < sequential_spec_blocks.size())
		{
			return sequential_spec_blocks[block_index];
		}

		// The blocks of the random queue are not next to each other, every one of them carries the index which it
		// begins at, so the block of the index is found by searching the beginning of the blocks.
		for (auto& random_block : random_spec_blocks)
		{
			if (random_block.begin_index <= index && index < random_block.begin_index + spec_block_capacity)
			{
				return random_block.block;
			}
		}

		return nullptr;
	}

	auto SubEventSpecManager::CreateSpecBlock(std::size_t index) -> SpecBlock*
	{
		// The block is aligned to its capacity, so the index of the block inside it is the remainder of the index,
		// and the block of the index is found by the index divided by the capacity.
		auto begin_index = (index / spec_block_capacity) * spec_block_capacity;

		auto block = static_cast<SpecBlock*>(resource->allocate(sizeof(SpecBlock), alignof(SpecBlock)));
		// Every spec of the block is initialized by the default value of EventSpecView, so a spec which is not
		// stored yet carries no id, and the id of the spec tells whether it is assigned.
		std::construct_at(block);

		// The block is moved into the sequential queue when it is next to the last block of it, and it is kept in
		// the random queue otherwise, which finds the block of an index by the index which it begins at.
		if (begin_index == sequential_spec_blocks.size() * spec_block_capacity)
		{
			sequential_spec_blocks.push_back(block);

			// The new block may make the blocks of the random queue next to the sequential queue, so the random
			// queue is scanned again after a block is moved into the sequential queue, until none of its blocks
			// fits any more.
			bool moved = true;
			while (moved)
			{
				moved = false;
				for (auto ite = random_spec_blocks.begin(); ite != random_spec_blocks.end(); ++ite)
				{
					if (ite->begin_index == sequential_spec_blocks.size() * spec_block_capacity)
					{
						sequential_spec_blocks.push_back(ite->block);
						random_spec_blocks.erase(ite);
						moved = true;
						break;
					}
				}
			}
		}
		else {
			random_spec_blocks.push_back(RandomSpecBlock{ block, begin_index });
		}

		return block;
	}

	bool SubEventSpecManager::AllocateEventSpec(EventID id, EventSpecView*& spec)
	{
		spec = nullptr;

		if (!id)
		{
			return false;
		}

		// The block of the id is created when it does not exist yet, and the spec of the id is the slot of it
		// inside the block, the block of an index always begins at its aligned index.
		auto block = FindSpecBlock(id.id);
		if (block == nullptr)
		{
			block = CreateSpecBlock(id.id);
		}

		auto& ref = block->specs[id.id % spec_block_capacity];
		if (ref.id)
		{
			// The id is already stored, so the strings which are stored with it are kept.
			return false;
		}

		ref.id = id;
		spec = &ref;
		return true;
	}

	bool SubEventSpecManager::AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line)
	{
		// The strings of the spec are only stored when the id is added for the first time.
		EventSpecView* ref = nullptr;
		if (!AllocateEventSpec(id, ref))
		{
			return false;
		}

		// The name and the file of the spec are written into the blocks of the strings as they are, the wide
		// characters are encoded into UTF-8 while they are written.
		ref->name_view = StoreString(event_name);
		if (need_file)
		{
			ref->line = line;
			ref->file_view = StoreString(file);
		}
		return true;
	}

	bool SubEventSpecManager::AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line)
	{
		// The strings of the spec are only stored when the id is added for the first time.
		EventSpecView* ref = nullptr;
		if (!AllocateEventSpec(id, ref))
		{
			return false;
		}

		if (need_file)
		{
			ref->line = line;
		}

		// The name of the event of the CPU scope logger is already UTF-8, so it is written into the blocks of the
		// strings without any conversion.
		ref->name_view = StoreString(event_name);
		if (need_file)
		{
			ref->file_view = StoreString(file);
		}
		return true;
	}

	auto SubEventSpecManager::GetEventSpec(EventID id) const ->EventSpecView
	{
		if (id)
		{
			// The spec of the id is the slot of it inside the block, and a spec which is not assigned carries no
			// id, so the empty spec of an event which is not stored is not returned.
			auto block = FindSpecBlock(id.id);
			if (block != nullptr)
			{
				auto const& ref = block->specs[id.id % spec_block_capacity];
				if (ref.id)
				{
					return ref;
				}
			}
		}
		return {};
	}

	auto EventSpecManager::GetEventSpec(EventID id) const ->EventSpecView
	{
		if (id)
		{
			if (id.id > std::numeric_limits<std::uint32_t>::max() / 2)
			{
				auto real_uint32 = ~static_cast<std::uint32_t>(id.id);
				return metadata_events.GetEventSpec({ real_uint32 });
			}
			else {
				return events.GetEventSpec(id);
			}
		}
		return {};
	}

	bool EventSpecManager::AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line)
	{
		if (id.id > std::numeric_limits<std::uint32_t>::max() / 2)
		{
			auto real_uint32 = ~static_cast<std::uint32_t>(id.id);
			return metadata_events.AddEvent({ real_uint32 }, event_name, {}, 0);
		}

		return events.AddEvent(id, event_name, file, line);
	}

	bool EventSpecManager::AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line)
	{
		if (id.id > std::numeric_limits<std::uint32_t>::max() / 2)
		{
			auto real_uint32 = ~static_cast<std::uint32_t>(id.id);
			return metadata_events.AddEvent({ real_uint32 }, event_name, {}, 0);
		}

		return events.AddEvent(id, event_name, file, line);
	}
}
