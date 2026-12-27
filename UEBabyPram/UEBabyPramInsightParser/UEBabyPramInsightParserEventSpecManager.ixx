module;

export module UEBabyPramInsightParserEventSpecManager;

import UEBabyPramInsightParserCommon;
import std;

export namespace UEBabyPram::InsightParser
{
	struct EventSpecManager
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

		EventSpecManager(Config config = {});
		EventSpecManager(EventSpecManager const&) = delete;
		EventSpecManager(EventSpecManager&& other);
		~EventSpecManager();

		EventSpecView GetEventSpec(EventID id) const;

		// The name and the file of the interface are stored as they are, the characters are encoded into UTF-8
		// while they are written into the blocks of the strings of the manager.
		bool AddEvent(EventID id, std::wstring_view event_name, std::wstring_view file, std::size_t line);
		bool AddEvent(EventID id, std::u8string_view event_name, std::u8string_view file, std::size_t line);

		// Visit every event spec which is managed by this manager, the order is unspecified.
		// The string views of the visited EventSpecView point into the blocks of the strings, so they stay
		// valid while this manager is alive. The visitor runs while the manager is shared locked, so the
		// visitor must not call back into this manager.
		template<typename VisitorT>
		void ForEachEvent(VisitorT&& visitor) const
		{
			std::shared_lock lock(spec_mutex);
			for (SpecBlock const* block : front_spec_blocks)
			{
				for (auto const& spec : block->specs)
				{
					if (spec.id)
					{
						visitor(spec);
					}
				}
			}
			for (auto const& item : middle_spec_blocks)
			{
				for (auto const& spec : item.second->specs)
				{
					if (spec.id)
					{
						visitor(spec);
					}
				}
			}
			for (SpecBlock const* block : back_spec_blocks)
			{
				for (auto const& spec : block->specs)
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

		// One block of the specs, it always begins at its aligned block index, which means that the block of
		// an event id is the id divided by spec_block_capacity, and the spec inside the block is the remainder.
		struct SpecBlock
		{
			std::array<EventSpecView, spec_block_capacity> specs;
		};

		// Find the block which the block index is in, or nullptr when the block is not created yet.
		SpecBlock* FindSpecBlock(std::size_t block_index);
		SpecBlock const* FindSpecBlock(std::size_t block_index) const;
		// Create the block of the block index and insert it into the front array, the back array or the middle map,
		// so that the blocks stay ordered at the two ends and the blocks between them are kept in the map.
		SpecBlock* CreateSpecBlock(std::size_t block_index);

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
		// The ordered blocks at the front of the block index range, their block indices begin at
		// front_begin_block and increase by one per element.
		std::pmr::vector<SpecBlock*> front_spec_blocks;
		std::size_t front_begin_block = 0;
		// The ordered blocks at the back of the block index range, their block indices begin at
		// back_begin_block and increase by one per element.
		std::pmr::vector<SpecBlock*> back_spec_blocks;
		std::size_t back_begin_block = 0;
		// The blocks between the front and the back sequences, keyed by their block index.
		std::pmr::map<std::size_t, SpecBlock*> middle_spec_blocks;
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
		// Guards the spec storage. Writers (AddEvent) take it exclusively, readers (GetEventSpec, ForEachEvent)
		// take it shared.
		mutable std::shared_mutex spec_mutex;
	};
}
