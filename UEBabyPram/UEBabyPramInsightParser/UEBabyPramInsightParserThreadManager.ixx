module;

export module UEBabyPramInsightParserThreadManager;

import UEBabyPramInsightParserCommon;
import std;

export namespace UEBabyPram::InsightParser
{
	struct ThreadManager
	{
		static constexpr std::size_t string_block_capacity = 1024 * 8;
		static constexpr std::size_t thread_block_capacity = 1024;

		struct Config
		{
			std::pmr::memory_resource* resource = std::pmr::get_default_resource();
		};

		struct ThreadInfo
		{
			ThreadID thread_id;
			ThreadSystemID thread_system_id;
			std::string_view thread_name;
		};

		ThreadManager(Config config = {});
		ThreadManager(ThreadManager const&) = delete;
		ThreadManager(ThreadManager&& other);
		~ThreadManager();

		bool AddThread(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name);
		std::optional<ThreadInfo> GetThreadInfo(ThreadID thread_id) const;
		std::optional<ThreadInfo> GetThreadInfo(ThreadSystemID thread_system_id) const;

	protected:

		struct StringBlock
		{
			std::array<char, string_block_capacity> characters;
		};

		struct ThreadBlock
		{
			std::array<ThreadInfo, thread_block_capacity> threads;
			std::size_t count = 0;
		};

		std::string_view StoreString(std::string_view string);
		ThreadInfo* AllocateThreadInfo();

		std::pmr::unordered_map<ThreadID, ThreadInfo*> thread_by_id;
		std::pmr::unordered_map<ThreadSystemID, ThreadInfo*> thread_by_system_id;
		std::pmr::vector<ThreadBlock*> thread_blocks;
		std::pmr::vector<StringBlock*> string_blocks;
		StringBlock* current_string_block = nullptr;
		std::size_t current_string_block_count = 0;
		std::pmr::memory_resource* resource;
		mutable std::shared_mutex mutex;
	};
}
