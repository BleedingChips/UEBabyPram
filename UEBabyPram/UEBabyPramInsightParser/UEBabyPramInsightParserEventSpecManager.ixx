module;

export module UEBabyPramInsightParserEventSpecManager;

import UEBabyPramInsightParserCommon;
import std;

export namespace UEBabyPram::InsightParser
{
	struct SubEventSpecManager
	{
		// How many characters one block of the strings holds.
		static constexpr std::size_t string_block_capacity = 1024 * 8;
		// How many specs one block of the specs holds.
		static constexpr std::size_t spec_block_capacity = 2048;

		struct Config
		{
			bool need_file = true;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		// The spec of one event, which is also the storage of the spec: the name and the file are the views
		// of the blocks of the strings, so they stay valid while the manager is alive.
		struct EventSpecView
		{
			EventID id;
			std::u8string_view name_view = u8"UnknowEvent";
			std::u8string_view file_view;
			std::size_t line = 0;
			operator bool() const { return id; }
		};

		SubEventSpecManager(Config config = {});
		SubEventSpecManager(SubEventSpecManager const&) = delete;
		SubEventSpecManager(SubEventSpecManager&&) = default;
		~SubEventSpecManager();

		// Store the name and the file of one event, false is returned when the event is already stored.
		bool AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line);
		bool AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line);
		EventSpecView GetEventSpec(EventID id) const;

		// Visit every stored event spec through the visitor, the order is unspecified.
		// The string views of the visited EventSpecView point into the blocks of the strings, which are never
		// moved, so they stay valid while the manager is alive.
		template<typename VisitorT>
		void ForEachEvent(VisitorT&& visitor) const
		{
			for (auto block : sequential_spec_blocks)
			{
				for (auto& spec : block->specs)
				{
					if (spec.id)
					{
						visitor(spec);
					}
				}
			}
			for (auto& random_block : random_spec_blocks)
			{
				for (auto& spec : random_block.block->specs)
				{
					if (spec.id)
					{
						visitor(spec);
					}
				}
			}
		}

	protected:

		// The characters of the strings of the events, they are kept in the blocks of string_block_capacity
		// characters. A string is written into the block which has room for it, and a string never crosses
		// the boundary of a block, so the characters of a string are always a slice of one block.
		struct StringBlock
		{
			std::array<char8_t, string_block_capacity> characters;
		};

		// One block of the specs, it always begins at its aligned index, which means that the block of the spec
		// index is the index divided by spec_block_capacity, and the spec inside the block is the remainder.
		struct SpecBlock
		{
			std::array<EventSpecView, spec_block_capacity> specs;
		};

		// One block of the random queue, which carries the index of the first spec of the block, so the block of
		// an index is found without knowing which block the index belongs to.
		struct RandomSpecBlock
		{
			SpecBlock* block = nullptr;
			std::size_t begin_index = 0;
		};

		// Find the block which the spec index is in, or nullptr when the block is not created yet.
		SpecBlock* FindSpecBlock(std::size_t index);
		SpecBlock const* FindSpecBlock(std::size_t index) const;
		// Create the block which the spec index is in, and put it into the queue which it belongs to.
		SpecBlock* CreateSpecBlock(std::size_t index);

		// Allocate the slot of the spec of the id: the block of the id is created when it does not exist yet, and the
		// slot is returned through the pointer. True is returned only when the spec is added for the first time, so
		// the strings of the spec are only stored by the first add of the id.
		bool AllocateEventSpec(EventID id, EventSpecView*& spec);

		// Write the name or the file of the event into the blocks of the strings and return the view of it.
		std::u8string_view StoreString(std::u8string_view string);
		// The wide characters are encoded into UTF-8 by a local buffer, and the UTF-8 string is stored with the same
		// rule as the string which is UTF-8 already. The characters which do not fit into the buffer are cut off.
		std::u8string_view StoreString(std::wstring_view string);
		// Write the characters of the string into the blocks of the strings as they are, and return the view of them.
		// The characters are written into the room which is left in the block which is being written when the room is
		// enough, and a new block is created otherwise. The characters which do not fit into one block are cut off,
		// because the characters of a string are always a slice of one block.
		std::u8string_view WriteString(std::u8string_view string);

		const bool need_file;
		// The blocks of the specs whose ids follow each other from 0: the block of the spec index is the index
		// divided by spec_block_capacity, so the block of an id is found without any search.
		std::pmr::vector<SpecBlock*> sequential_spec_blocks;
		// The blocks of the specs whose ids are not next to the last block of the sequential queue, every block
		// carries the index which it begins at, so the block of an id is found by searching the blocks.
		std::pmr::vector<RandomSpecBlock> random_spec_blocks;
		// The blocks of the characters, they own the characters of the strings of the events.
		std::pmr::vector<StringBlock*> string_blocks;
		// The block which is being written, it is where the next string is written into, and it is empty when no
		// string is stored yet.
		StringBlock* current_block = nullptr;
		// How many characters are written into current_block, which is where the next character is written to.
		// The count is kept here instead of the block, because it only means something together with the block
		// which is being written.
		std::size_t current_block_count = 0;
		// The resource which the blocks of the characters are allocated from and freed to.
		std::pmr::memory_resource* resource;
	};

	struct EventSpecManager
	{

		using EventSpecView = typename SubEventSpecManager::EventSpecView;

		struct Config
		{
			bool need_file = true;
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		EventSpecManager(Config config = {})
			: events(
				SubEventSpecManager::Config{ config.need_file, config.resource }
			),
			metadata_events(
				SubEventSpecManager::Config{ false, config.resource }
			)
		{

		}

		EventSpecManager(EventSpecManager&&) = default;
		EventSpecManager(EventSpecManager const&) = delete;

		EventSpecView GetEventSpec(EventID id) const;

		// The name and the file of the interface are stored as they are, the characters are encoded into UTF-8
		// while they are written into the blocks of the strings of the manager of the events.
		bool AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line);
		bool AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line);

		// Visit every event spec which is managed by this manager, the order is unspecified.
		// The string views of the visited EventSpecView point into the blocks of the strings of the managers
		// below, so they stay valid while this manager is alive.
		template<typename VisitorT>
		void ForEachEvent(VisitorT&& visitor) const
		{
			events.ForEachEvent(visitor);
			metadata_events.ForEachEvent(visitor);
		}

	protected:

		SubEventSpecManager events;
		SubEventSpecManager metadata_events;
	};
}
