// Compare the call trees of a real utrace produced by DefaultThreadTimeLine with the leaf paths
// restored from CompressedThreadTimeLine. The trace is parsed twice, once per timeline, and every
// thread is compared by its path count, its tree count and two order-independent path hashes.

import std;
import Potato;
import UEBabyPramInsightParser;
import UEBabyPramInsightParserDefaultThreadTimeLine;

using namespace UEBabyPram::InsightParser;

namespace
{
	struct ThreadStats
	{
		std::uint64_t path_count = 0;
		std::uint64_t path_hash_sum = 0;
		std::uint64_t path_hash_xor = 0;
		std::uint64_t tree_count = 0;

		bool operator==(ThreadStats const&) const = default;
	};

	using StatsMap = std::unordered_map<ThreadID, ThreadStats>;

	std::uint64_t MixHash(std::uint64_t hash, std::uint64_t value)
	{
		hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
		return hash;
	}

	void AddPath(ThreadStats& stats, std::uint64_t path_hash)
	{
		++stats.path_count;
		stats.path_hash_sum += path_hash;
		stats.path_hash_xor ^= path_hash;
	}

	struct DefaultNode
	{
		EventID event_id;
		DurationSec begin_time = DurationSec::zero();
		DurationSec end_time = DurationSec::zero();
		DurationSec exclude_time = DurationSec::zero();
		std::uint32_t parent = std::numeric_limits<std::uint32_t>::max();
		std::vector<std::uint32_t> children;
	};

	void ComputeExcludeAndPaths(ThreadStats& stats, std::vector<DefaultNode>& nodes)
	{
		// The exclude time is accumulated with the same gaps as the timeline: from the begin of the
		// event to the first child, between the children, and from the last child to the end.
		for (DefaultNode& node : nodes)
		{
			DurationSec last_time = node.begin_time;
			DurationSec exclude_time = DurationSec::zero();
			for (std::uint32_t child_index : node.children)
			{
				DefaultNode const& child = nodes[child_index];
				exclude_time += child.begin_time - last_time;
				last_time = child.end_time;
			}
			exclude_time += node.end_time - last_time;
			node.exclude_time = exclude_time;
		}

		std::vector<std::uint32_t> path;
		for (std::uint32_t index = 0; index < nodes.size(); ++index)
		{
			if (!nodes[index].children.empty())
			{
				continue;
			}

			path.clear();
			for (
				std::uint32_t current = index;
				current != std::numeric_limits<std::uint32_t>::max();
				current = nodes[current].parent
				)
			{
				path.push_back(current);
			}
			std::reverse(path.begin(), path.end());

			std::uint64_t hash = 1469598103934665603ull;
			hash = MixHash(hash, path.size());
			for (std::uint32_t node_index : path)
			{
				DefaultNode const& node = nodes[node_index];
				hash = MixHash(hash, node.event_id.id);
				hash = MixHash(hash, std::bit_cast<std::uint64_t>(node.begin_time.count()));
				hash = MixHash(hash, std::bit_cast<std::uint64_t>(node.end_time.count()));
				hash = MixHash(hash, std::bit_cast<std::uint64_t>(node.exclude_time.count()));
			}
			AddPath(stats, hash);
		}
	}

	void ProcessDefaultTree(StatsMap& stats_map, ThreadCPUEventView view)
	{
		std::vector<DefaultNode> nodes;
		std::vector<std::uint32_t> stack;
		for (ThreadCPUEventEntry const& entry : view.view)
		{
			if (entry.event_id)
			{
				std::uint32_t index = static_cast<std::uint32_t>(nodes.size());
				DefaultNode node;
				node.event_id = entry.event_id;
				node.begin_time = entry.time;
				node.end_time = entry.time;
				if (!stack.empty())
				{
					node.parent = stack.back();
					nodes[node.parent].children.push_back(index);
				}
				nodes.push_back(std::move(node));
				stack.push_back(index);
			}
			else if (!stack.empty())
			{
				nodes[stack.back()].end_time = entry.time;
				stack.pop_back();
			}
		}

		if (nodes.empty())
		{
			return;
		}

		ThreadStats& stats = stats_map[view.thread_id];
		++stats.tree_count;
		ComputeExcludeAndPaths(stats, nodes);
	}

	// Merge the root-to-leaf path snapshots of one tree. A later snapshot carries the finalized time
	// of the ancestors which it shares with an earlier snapshot, so the fields of the matched nodes
	// are updated.
	struct TreeBuilder
	{
		std::vector<DefaultNode> nodes;
		std::uint32_t root = std::numeric_limits<std::uint32_t>::max();
		std::vector<std::uint32_t> previous_path_nodes;
		std::vector<CompressedThreadEvent> previous_path_events;
		std::uint32_t previous_pointer = 0;

		void Reset()
		{
			nodes.clear();
			root = std::numeric_limits<std::uint32_t>::max();
			previous_path_nodes.clear();
			previous_path_events.clear();
			previous_pointer = 0;
		}

		void AddPath(std::span<CompressedThreadEvent const> events, std::uint32_t pointer)
		{
			std::size_t const limit = std::min<std::size_t>(
				std::min<std::size_t>(previous_path_events.size(), events.size()),
				previous_pointer
			);
			std::size_t shared = 0;
			while (shared < limit)
			{
				if (
					previous_path_events[shared].event_id != events[shared].event_id
					|| previous_path_events[shared].begin_time != events[shared].begin_time
					)
				{
					break;
				}
				++shared;
			}

			std::vector<std::uint32_t> path;
			path.resize(events.size());
			for (std::size_t depth = 0; depth < shared; ++depth)
			{
				std::uint32_t const node_index = previous_path_nodes[depth];
				path[depth] = node_index;
				nodes[node_index].end_time = events[depth].end_time;
				nodes[node_index].exclude_time = events[depth].exclude_time;
			}

			for (std::size_t depth = shared; depth < events.size(); ++depth)
			{
				CompressedThreadEvent const& event = events[depth];
				std::uint32_t index = static_cast<std::uint32_t>(nodes.size());
				DefaultNode node;
				node.event_id = event.event_id;
				node.begin_time = event.begin_time;
				node.end_time = event.end_time;
				node.exclude_time = event.exclude_time;
				if (depth > 0)
				{
					node.parent = path[depth - 1];
					nodes[node.parent].children.push_back(index);
				}
				else
				{
					root = index;
				}
				nodes.push_back(std::move(node));
				path[depth] = index;
			}

			previous_path_nodes = std::move(path);
			previous_path_events.assign(events.begin(), events.end());
			previous_pointer = pointer;
		}
	};

	using BuilderMap = std::unordered_map<ThreadID, TreeBuilder>;

	struct GrowthStats
	{
		struct DescriptorMax
		{
			std::uint32_t data_offset = 0;
			std::uint32_t event_count = 0;
			std::uint32_t compressed_pointer = 0;
			std::uint32_t baseline_index = 0;
#ifndef NDEBUG
			std::uint32_t compressed_area_offset = 0;
#endif
			std::uint32_t snapshot_event_count = 0;
		};

		std::map<std::uint32_t, std::uint64_t> local_growth_factors;
		std::map<std::uint32_t, std::uint64_t> data_growth_factors;
		std::map<std::uint32_t, std::uint64_t> control_growth_factors;
		std::map<std::uint32_t, std::uint64_t> baseline_per_batch;
		std::map<std::uint32_t, std::uint64_t> compressed_per_batch;
		std::map<std::uint32_t, std::uint64_t> trees_per_batch;
		std::map<std::uint32_t, std::uint64_t> chains_per_batch;
		std::uint64_t batch_count = 0;
		std::uint64_t total_baselines = 0;
		std::uint64_t total_compressed = 0;
		std::uint64_t total_data_events = 0;
		std::uint64_t total_raw_events = 0;
		std::uint64_t total_tree_ends = 0;
		std::uint64_t total_chains = 0;
		std::uint64_t total_data_capacity_events = 0;
		DescriptorMax descriptor_max;
	};

	void ProcessCompressedBatch(
		StatsMap& stats_map,
		BuilderMap& builders,
		GrowthStats& growth,
		CompressedThreadEventBatch& batch
	)
	{
		std::array<
			CompressedThreadEvent,
			compressed_thread_event_decompress_temp_buffer_bytes / sizeof(CompressedThreadEvent)
		> temp_buffer;
		auto descriptors = batch.GetDescriptors();
		std::uint32_t baseline_count = 0;
		std::uint32_t compressed_count = 0;
		std::uint32_t tree_end_count = 0;
		for (std::size_t index = 0; index < descriptors.size(); ++index)
		{
			CompressedThreadEventDescriptor const& descriptor = descriptors[index];
			if (descriptor.compressed_pointer == 0)
			{
				++tree_end_count;
			}
			if (descriptor.kind == CompressedThreadEventDescriptorKind::Baseline)
			{
				++baseline_count;
				growth.total_data_events +=
					static_cast<std::uint64_t>(descriptor.snapshot_event_count)
					- static_cast<std::uint64_t>(descriptor.compressed_pointer);
			}
			else if (descriptor.kind == CompressedThreadEventDescriptorKind::Compressed)
			{
				++compressed_count;
				growth.total_data_events += descriptor.event_count;
			}
			else
			{
				growth.total_raw_events += descriptor.event_count;
			}
			growth.descriptor_max.data_offset = std::max(growth.descriptor_max.data_offset, descriptor.data_offset);
			growth.descriptor_max.event_count = std::max(
				growth.descriptor_max.event_count,
				static_cast<std::uint32_t>(descriptor.event_count)
			);
			growth.descriptor_max.compressed_pointer = std::max(
				growth.descriptor_max.compressed_pointer,
				static_cast<std::uint32_t>(descriptor.compressed_pointer)
			);
			growth.descriptor_max.baseline_index = std::max(growth.descriptor_max.baseline_index, descriptor.baseline_index);
#ifndef NDEBUG
			growth.descriptor_max.compressed_area_offset = std::max(growth.descriptor_max.compressed_area_offset, descriptor.compressed_area_offset);
#endif
			growth.descriptor_max.snapshot_event_count = std::max(
				growth.descriptor_max.snapshot_event_count,
				static_cast<std::uint32_t>(descriptor.snapshot_event_count)
			);
			if (descriptor.kind == CompressedThreadEventDescriptorKind::Raw)
			{
				continue;
			}
			if (descriptor.kind == CompressedThreadEventDescriptorKind::Compressed)
			{
				batch.ApplyDescriptor(index, temp_buffer);
			}
			auto restored = batch.GetRestoredEventQueue(index);
			TreeBuilder& builder = builders[batch.thread_id];
			builder.AddPath(restored, descriptor.compressed_pointer);
			if (descriptor.compressed_pointer == 0)
			{
				ThreadStats& stats = stats_map[batch.thread_id];
				ComputeExcludeAndPaths(stats, builder.nodes);
				++stats.tree_count;
				builder.Reset();
			}
		}

		++growth.batch_count;
		growth.total_baselines += baseline_count;
		growth.total_compressed += compressed_count;
		++growth.baseline_per_batch[baseline_count];
		++growth.compressed_per_batch[compressed_count];
		++growth.trees_per_batch[tree_end_count];
		growth.total_tree_ends += tree_end_count;
		++growth.chains_per_batch[static_cast<std::uint32_t>(descriptors.size())];
		growth.total_chains += descriptors.size();
		growth.total_data_capacity_events += batch.event_capacity;
		std::uint32_t const data_growth_factor = static_cast<std::uint32_t>(
			(batch.event_bytes + 64)
			/ (1024 * sizeof(CompressedThreadEvent))
		);
		std::uint32_t const control_growth_factor = static_cast<std::uint32_t>(
			(batch.control_bytes + 64)
			/ (512 * sizeof(CompressedThreadEventDescriptor))
		);
		++growth.data_growth_factors[data_growth_factor];
		++growth.control_growth_factors[control_growth_factor];
	}

	struct CompareParser : public ParserInterface, public DefaultThreadTimeLineReceiver
	{
		bool use_compressed = false;
		bool no_parent_mode = false;
		StatsMap stats;
		BuilderMap builders;
		GrowthStats growth;
		std::unordered_map<ThreadID, CompressedThreadTimeLine*> compressed_timelines;

		virtual std::unique_ptr<ThreadTimeLineInterface> CreateThreadTimeLine(ThreadID thread_id) override
		{
			if (use_compressed)
			{
				CompressedThreadTimeLine::Config config;
				config.no_parent_mode = no_parent_mode;
				auto timeline = std::make_unique<CompressedThreadTimeLine>(thread_id, *this, config);
				compressed_timelines.emplace(thread_id, timeline.get());
				return timeline;
			}
			return std::make_unique<DefaultThreadTimeLine>(thread_id, *this);
		}

		virtual bool IsParserRequired(ParserRequireFlag flag) const override
		{
			return flag == ParserRequireFlag::EVENT_SPEC
				|| flag == ParserRequireFlag::CPU_EVENT;
		}

		virtual void OnCPUStackTree(ThreadCPUEvent& event) override
		{
			ProcessDefaultTree(stats, ThreadCPUEventView(event));
		}

		virtual void OnCompressedThreadEventBatch(CompressedThreadEventBatch batch) override
		{
			ProcessCompressedBatch(stats, builders, growth, batch);
		}
	};

	struct NoopContextWrapper : ContextWrapperInterface
	{
		virtual void AddAsyncFuntion(AsyncFunctionT, void*) override {}
		virtual void StartAsync() override {}
		virtual void FlushAndEndAsync() override {}
	};

	bool ReadTrace(
		std::filesystem::path const& path,
		bool use_compressed,
		StatsMap& stats,
		GrowthStats* growth = nullptr,
		bool no_parent_mode = false
	)
	{
		Potato::Document::DocumentReader reader(path);
		if (!reader)
		{
			std::println("Cannot open trace: {}", path.generic_string());
			return false;
		}

		CompareParser parser;
		parser.use_compressed = use_compressed;
		parser.no_parent_mode = no_parent_mode;
		DcomentWrapper input(reader);
		NoopContextWrapper wrapper;
		ExecuteParser(input, parser, wrapper);
		stats = std::move(parser.stats);
		if (growth != nullptr)
		{
			*growth = std::move(parser.growth);
			for (auto const& [thread_id, timeline] : parser.compressed_timelines)
			{
				++growth->local_growth_factors[timeline->GetLocalGrowthFactor()];
			}
		}
		return true;
	}

	void PrintFactorDistribution(
		std::string_view name,
		std::map<std::uint32_t, std::uint64_t> const& distribution
	)
	{
		std::print("  {}:", name);
		for (auto const& [factor, count] : distribution)
		{
			std::print(" N={} -> {}", factor, count);
		}
		std::println();
	}

	void PrintCountDistribution(
		std::string_view name,
		std::map<std::uint32_t, std::uint64_t> const& distribution,
		std::uint64_t total,
		std::uint64_t batch_count
	)
	{
		double const average = batch_count == 0
			? 0.0
			: static_cast<double>(total) / static_cast<double>(batch_count);
		std::uint32_t const minimum = distribution.empty() ? 0 : distribution.begin()->first;
		std::uint32_t const maximum = distribution.empty() ? 0 : distribution.rbegin()->first;
		auto kth_value = [&distribution](std::uint64_t rank) -> std::uint32_t
		{
			std::uint64_t cumulative = 0;
			for (auto const& [count, batches] : distribution)
			{
				cumulative += batches;
				if (rank < cumulative)
				{
					return count;
				}
			}
			return distribution.empty() ? 0 : distribution.rbegin()->first;
		};
		double const median = batch_count == 0
			? 0.0
			: (
				static_cast<double>(kth_value((batch_count - 1) / 2))
				+ static_cast<double>(kth_value(batch_count / 2))
			) / 2.0;
		std::println(
			"  {} per batch: min={}, max={}, avg={:.3f}, median={:.3f}",
			name,
			minimum,
			maximum,
			average,
			median
		);
	}

	void PrintGrowthStats(GrowthStats const& growth)
	{
		std::println("compressed timeline growth statistics:");
		std::println(
			"  transmissions={}, baselines={}, compressed={}",
			growth.batch_count,
			growth.total_baselines,
			growth.total_compressed
		);
		PrintFactorDistribution("local block N (threads)", growth.local_growth_factors);
		PrintFactorDistribution("data block N (batches)", growth.data_growth_factors);
		PrintFactorDistribution("control block N (batches)", growth.control_growth_factors);
		PrintCountDistribution(
			"baseline",
			growth.baseline_per_batch,
			growth.total_baselines,
			growth.batch_count
		);
		PrintCountDistribution(
			"compressed",
			growth.compressed_per_batch,
			growth.total_compressed,
			growth.batch_count
		);
		double const data_events_average = growth.batch_count == 0
			? 0.0
			: static_cast<double>(growth.total_data_events)
				/ static_cast<double>(growth.batch_count);
		std::println(
			"  data events per batch: avg={:.3f}",
			data_events_average
		);
		std::println(
			"  descriptor max: data_offset={}, event_count={}, compressed_pointer={}, baseline_index={}, snapshot_event_count={}",
			growth.descriptor_max.data_offset,
			growth.descriptor_max.event_count,
			growth.descriptor_max.compressed_pointer,
			growth.descriptor_max.baseline_index,
			growth.descriptor_max.snapshot_event_count
		);
	}

	void PrintNoParentStats(GrowthStats const& growth)
	{
		std::println("no-parent mode statistics:");
		double const raw_events_average = growth.batch_count == 0
			? 0.0
			: static_cast<double>(growth.total_raw_events)
				/ static_cast<double>(growth.batch_count);
		double const utilization = growth.total_data_capacity_events == 0
			? 0.0
			: 100.0 * static_cast<double>(growth.total_raw_events)
				/ static_cast<double>(growth.total_data_capacity_events);
		std::println(
			"  transmissions={}, raw_events={}, capacity_events={}, avg_raw_events={:.3f}, utilization={:.3f}%",
			growth.batch_count,
			growth.total_raw_events,
			growth.total_data_capacity_events,
			raw_events_average,
			utilization
		);
		PrintFactorDistribution("local block N (threads)", growth.local_growth_factors);
		PrintFactorDistribution("data block N (batches)", growth.data_growth_factors);
		PrintFactorDistribution("control block N (batches)", growth.control_growth_factors);
		PrintCountDistribution(
			"trees",
			growth.trees_per_batch,
			growth.total_tree_ends,
			growth.batch_count
		);
		PrintCountDistribution(
			"chains",
			growth.chains_per_batch,
			growth.total_chains,
			growth.batch_count
		);
	}

	std::uint64_t SumPathCount(StatsMap const& stats)
	{
		std::uint64_t total = 0;
		for (auto const& [thread_id, thread_stats] : stats)
		{
			total += thread_stats.path_count;
		}
		return total;
	}

	std::uint64_t SumTreeCount(StatsMap const& stats)
	{
		std::uint64_t total = 0;
		for (auto const& [thread_id, thread_stats] : stats)
		{
			total += thread_stats.tree_count;
		}
		return total;
	}
}

int main(int argc, char* argv[])
{
	if (argc < 2)
	{
		std::println("Usage: CompressedThreadTimeLineUTraceTest <trace.utrace> [noparent]");
		return 0;
	}

	std::filesystem::path const trace_path(argv[1]);
	bool const no_parent_mode =
		argc >= 3 && std::string_view(argv[2]) == "noparent";
	if (no_parent_mode)
	{
		StatsMap unused_stats;
		GrowthStats no_parent_growth;
		if (!ReadTrace(trace_path, true, unused_stats, &no_parent_growth, true))
		{
			return 1;
		}
		std::println(
			"trace={} mode=no-parent threads={}",
			trace_path.generic_string(),
			no_parent_growth.local_growth_factors.empty()
				? 0
				: [&]() {
					std::uint64_t threads = 0;
					for (auto const& [factor, count] : no_parent_growth.local_growth_factors)
					{
						threads += count;
					}
					return threads;
				}()
		);
		PrintNoParentStats(no_parent_growth);
		return 0;
	}

	StatsMap default_stats;
	if (!ReadTrace(trace_path, false, default_stats))
	{
		return 1;
	}
	StatsMap compressed_stats;
	GrowthStats compressed_growth;
	if (!ReadTrace(trace_path, true, compressed_stats, &compressed_growth))
	{
		return 1;
	}

	std::size_t failure_count = 0;
	if (default_stats.size() != compressed_stats.size())
	{
		std::println(
			"FAILED: thread count default={} compressed={}",
			default_stats.size(),
			compressed_stats.size()
		);
		++failure_count;
	}

	for (auto const& [thread_id, default_thread_stats] : default_stats)
	{
		auto const found = compressed_stats.find(thread_id);
		if (found == compressed_stats.end())
		{
			std::println("FAILED: thread {} is missing from the compressed result", thread_id.id);
			++failure_count;
			continue;
		}
		if (found->second != default_thread_stats)
		{
			std::println(
				"FAILED: thread {} default(paths={}, trees={}, sum={:#x}, xor={:#x}) compressed(paths={}, trees={}, sum={:#x}, xor={:#x})",
				thread_id.id,
				default_thread_stats.path_count,
				default_thread_stats.tree_count,
				default_thread_stats.path_hash_sum,
				default_thread_stats.path_hash_xor,
				found->second.path_count,
				found->second.tree_count,
				found->second.path_hash_sum,
				found->second.path_hash_xor
			);
			++failure_count;
		}
	}

	for (auto const& [thread_id, compressed_thread_stats] : compressed_stats)
	{
		if (default_stats.find(thread_id) == default_stats.end())
		{
			std::println("FAILED: thread {} is missing from the default result", thread_id.id);
			++failure_count;
		}
	}

	std::println(
		"trace={} threads={} paths={} trees={} failures={}",
		trace_path.generic_string(),
		default_stats.size(),
		SumPathCount(default_stats),
		SumTreeCount(default_stats),
		failure_count
	);
	PrintGrowthStats(compressed_growth);

	if (failure_count == 0)
	{
		std::println("All compressed trees match the default trees.");
		return 0;
	}
	return 1;
}
