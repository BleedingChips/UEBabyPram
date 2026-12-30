module;

module UEBabyPramInsightParserThreadManager;

import UEBabyPramInsightParserCommon;
import std;

namespace UEBabyPram::InsightParser
{
	ThreadManager::ThreadManager(Config config)
		: thread_by_id(config.resource)
		, thread_by_system_id(config.resource)
		, thread_blocks(config.resource)
		, string_blocks(config.resource)
		, resource(config.resource)
	{
	}

	ThreadManager::ThreadManager(ThreadManager&& other)
		: thread_by_id(other.resource)
		, thread_by_system_id(other.resource)
		, thread_blocks(other.resource)
		, string_blocks(other.resource)
		, resource(other.resource)
	{
		std::unique_lock lock(other.mutex);

		thread_by_id = std::move(other.thread_by_id);
		thread_by_system_id = std::move(other.thread_by_system_id);
		thread_blocks = std::move(other.thread_blocks);
		string_blocks = std::move(other.string_blocks);
		current_string_block = other.current_string_block;
		current_string_block_count = other.current_string_block_count;
		other.current_string_block = nullptr;
		other.current_string_block_count = 0;
	}

	ThreadManager::~ThreadManager()
	{
		for (auto block : thread_blocks)
		{
			resource->deallocate(block, sizeof(ThreadBlock), alignof(ThreadBlock));
		}
		for (auto block : string_blocks)
		{
			resource->deallocate(block, sizeof(StringBlock), alignof(StringBlock));
		}
	}

	std::string_view ThreadManager::StoreString(std::string_view string)
	{
		if (string.empty())
		{
			return {};
		}

		if (current_string_block != nullptr)
		{
			auto room = string_block_capacity - current_string_block_count;
			if (string.size() <= room)
			{
				auto offset = current_string_block_count;
				std::copy(string.begin(), string.end(), current_string_block->characters.data() + offset);
				current_string_block_count += string.size();
				return std::string_view{ current_string_block->characters.data() + offset, string.size() };
			}
		}

		auto block = static_cast<StringBlock*>(resource->allocate(sizeof(StringBlock), alignof(StringBlock)));
		std::construct_at(block);
		string_blocks.push_back(block);
		current_string_block = block;
		current_string_block_count = 0;

		auto size = std::min(string.size(), string_block_capacity);
		std::copy(string.begin(), string.begin() + size, block->characters.data());
		current_string_block_count = size;
		return std::string_view{ block->characters.data(), size };
	}

	auto ThreadManager::AllocateThreadInfo() -> ThreadInfo*
	{
		if (thread_blocks.empty() || thread_blocks.back()->count == thread_block_capacity)
		{
			auto block = static_cast<ThreadBlock*>(resource->allocate(sizeof(ThreadBlock), alignof(ThreadBlock)));
			std::construct_at(block);
			thread_blocks.push_back(block);
		}

		ThreadBlock& block = *thread_blocks.back();
		ThreadInfo* info = &block.threads[block.count];
		++block.count;
		return info;
	}

	bool ThreadManager::AddThread(ThreadID thread_id, ThreadSystemID thread_system_id, std::string_view thread_name)
	{
		std::unique_lock lock(mutex);

		if (!thread_id)
		{
			return false;
		}

		if (
			thread_by_id.find(thread_id) != thread_by_id.end()
			|| thread_by_system_id.find(thread_system_id) != thread_by_system_id.end()
			)
		{
			return false;
		}

		ThreadInfo* info = AllocateThreadInfo();
		info->thread_id = thread_id;
		info->thread_system_id = thread_system_id;
		info->thread_name = StoreString(thread_name);
		thread_by_id.emplace(thread_id, info);
		thread_by_system_id.emplace(thread_system_id, info);
		return true;
	}

	auto ThreadManager::GetThreadInfo(ThreadID thread_id) const -> std::optional<ThreadInfo>
	{
		std::shared_lock lock(mutex);

		auto found = thread_by_id.find(thread_id);
		if (found == thread_by_id.end())
		{
			return std::nullopt;
		}
		return *found->second;
	}

	auto ThreadManager::GetThreadInfo(ThreadSystemID thread_system_id) const -> std::optional<ThreadInfo>
	{
		std::shared_lock lock(mutex);

		auto found = thread_by_system_id.find(thread_system_id);
		if (found == thread_by_system_id.end())
		{
			return std::nullopt;
		}
		return *found->second;
	}
}
