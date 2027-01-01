module;

#include <cassert>
#include <re2/re2.h>

module UEBabyPramInsightFilterCLI;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightFilterAssetLoading;
import UEBabyPramInsightFilterMetaDataTest;
import UEBabyPramInsightFilterGameThread;
import UEBabyPramInsightFilterEventFilter;
import UEBabyPramInsightFilterEventSearch;
import UEBabyPramInsightFilterEventStatistic;
import UEBabyPramInsightFilterCompressedEventStatistic;
import UEBabyPramInsightFilterExcludeStatistic;
import UEBabyPramInsightFilterEventDetail;
import UEBabyPramInsightFilterFlameGraph;
import UEBabyPramInsightFilterThreadSearch;
import UEBabyPramInsightFilterContextSwitchStatistic;
import UEBabyPramInsightFilterMemoryStatistic;
import UEBabyPramInsightFilterMemoryTagSearch;
import UEBabyPramInsightFilterMemoryValue;
import UEBabyPramInsightFilterBookMarks;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace Potato;

	namespace
	{
		// The version of the tool, which -v --version reports. It is kept in the command line of this tool only, so the
		// log filter carries its own version and a new version of one tool never rebuilds the other one.
		constexpr std::string_view version = "1.6";
		// The asset loading parser is temporarily not reachable from the command line.
		constexpr bool enable_asset_loading = false;
		// The exclude statistic parser is temporarily not reachable from the command line.
		constexpr bool enable_exclude_statistic = false;

		void PrintGeneralHelp()
		{
			// The help text is longer than the limit of the compile time string template argument (8192 characters), so it
			// is printed in parts: the first part carries the header and the parts which follow only continue the text, the
			// newline which a part ends with is the one which the log appends by itself.
			Log::Log<CommandLineLogCategory, Log::LogLevel::Display, LR"HELP(
UEBabyPramInsightFilter, report the GameThread timing and the memory channel of an unreal insight .utrace file.

Usage: UEBabyPramInsightFilter -f <trace> [mode] [options]
  The default mode reports the GameThread frames, the other modes report what an option asks for and
  only one of them runs at a time. Every report goes to the log unless -o or -a names a file.

  Query, which the modes -es, -ces, -ex, -ed, -ef, -ms, -mv, -cs and -bm carry:
    <query>   := <element> [ '&' <condition> ]*
    <condition> := Time '=' ( '[' <time> ',' <time> ']' | '(' <time> ',' <time> ')' )+
                 | 'P' ':' <chain>
                 | 'C' ':' <chain>
                 | 'Thread' '=' (^regex^)
                 | 'Tracker' '=' (^regex^)
    <chain>   := <element> ( '->' <element> )*
    <element> := % | %% | (^regex^) | %(^regex^)
    <time>    := 90s | 1m30s | 1m30.5s | 30.5s

    The query chain carries one element, the chain of the P and the C condition may carry more of
    them. Every regular expression matches the whole name of an event. (^regex^) counts every
    matched event by its name, % is the same as (^.*^), %(^regex^) merges every matched event into
    one statistic, and %% is the same as %(^.*^). The matching is recursive: the children of a
    matched event are searched as well. A non-merged element counts every match, including a child
    whose event id is the same as the id of its parent, while a merged element collapses its
    nested matches into the outer one.
    P: and C: take a chain of elements and require the matched event to carry it as its ancestors
    (P) or as its descendants (C); the events which only complete that chain are not counted.
    Time: [a, b] counts an occurrence only when its whole time range is inside the range, (a, b)
    counts it when the range overlaps it, and the ranges of one condition may mix the two brackets.
    Thread selects the thread of the call stacks, Tracker selects the memory tracker.
    The memory modes read the name of a tag as its '/' separated segments: the single element matches
    any one segment, P: requires the segments above it to carry the chain, and C: requires the
    segments below it to carry the chain.
    Every mode reads only the conditions which it needs and rejects the others, so a query which
    was written for another mode is reported instead of selecting more data than expected:
      -es, -ex, -ed, -ef  read Time, Thread, P and C
      -ms, -mv       read Time, Tracker, P and C
      -cs            reads Time and Thread, and only the '%' chain element
      -bm            reads one chain element, which matches the decoded bookmark text, and Time
)HELP">();

			Log::LogTo<Log::DefaultLogFormatter, LR"HELP(
  -r, --regex <regex>
      Report the location of every event whose whole name is matched, -mlc limits the count.

  -es, --event_stat <query>
      The statistics of the chain element: the count, the total, the mean and the top occurrences
      (-tx). The events are ordered by -esr, which defaults to max_duration, and -meoc limits how
      many of them are printed per query. The standard deviation of the duration and the exclude
      time and both fixed-bucket histograms are always collected. The query may be given more than
      once, and every query keeps its own statistics.

  -ces, --compressed_event_stat <query>
      The same statistics as -es, but the parser builds the call stacks with CompressedThreadTimeLine.
      The matching tasks consume the compressed data and restore each tree before matching it.

  -ex, --exclude_stat <query>
      Temporarily disabled.

  -ed, --event_detail <query>
      The matched events with their subtree, the events which only complete the P or the C
      condition are left out (-mvc, -mnc, -md and -edf). With -edf only the nodes whose event id
      is matched by the query are printed; the omitted nodes are marked with '...', and the merged
      and non-merged elements behave the same.

  -ef, --event_flame_graph <query>
      The same subtrees folded into a flame graph, or into a folded stack file when -fs names one.
      The statistics and the report are split by ThreadId: every thread has its own -mvc longest
      trees and its own section, which reports its ThreadName, ThreadID and Total.

  -ts, --thread_search <regex>
      Every thread whose whole name is matched.

  -cs, --context_switch_stat <query>
      The active time of every thread on every core, from the ContextSwitch events. A Core Share
      section first sums the active time of all counted threads on every core and reports its share
      of the time window; the cores are collected from every event before the thread filter. Then
      every thread is reported with its total and its per-core Active, Share and Count, ordered by
      the total Active. A thread is only counted when its info is discovered and its name matches
      Thread; an event whose thread has no info is skipped. The chain only accepts the '%' element
      and is ignored; Time marks the time window (the whole range of the ContextSwitch events when
      it is not given). The events are clipped to the window, and both brackets only describe the
      window here.

  -ms, --memory_stat <query>
      The statistics of every memory tag which the query selects, per tracker: the first, the last,
      the largest and the smallest value, the mean, and the trend of the tag: the interval between
      the first largest value and the first smallest one, in the order of the time, the value at 20%,
      40%, 60% and 80% of it, the slope of every one of those parts and the standard deviation of the
      slopes. -msr orders the rows and -mst limits how many of them are printed.

  -mv, --memory_value <query>
      The shape of the time line of every selected tag. By default the extremum points are
      printed: the samples where the slope changes from positive to negative or from negative to
      positive (a slope of 0 is not a turning point). The report tells the count of every extremum
      point of the tag, -mvs drops the extremum points whose absolute slope is below the ratio of
      the largest one, and -mvp limits how many of them are printed; the last printed peak carries
      the LastPeak role, and the first, last, maximum and minimum samples are always added.
      --all_samples splits the time range into -mvp equal segments instead: every segment prints
      its start, end, max and min samples with their time, value and slope, followed by the mean,
      median and standard deviation of the segment. The points are sorted by time.

  -mt, --memory_tag <regex>
      Every memory spec whose whole name is matched: the tags, the memory trackers and the tag sets.

  -mtt, --memory_tracker <regex>
      Only the memory trackers whose whole name is matched, which is the spec of the LLM channel
      which produces the snapshots.

  -bm, --bookmarks <query>
      The bookmark events whose decoded text is matched by the only element of the chain and whose
      time point is inside one of the ranges of Time. Both brackets are the same for a point; a
      query with no time condition selects every time. The report prints the event time and text
      only, not the id or the call stack.

  -al, --asset_loading
      Print every async asset loading event as a raw callback line: OnLoadingAsyncState,
      OnPackageSummary, OnLoadingLinkerState, OnLoadingClassInfo and OnLoadingBatchState. The
      ids are reported with their typed id values and the names with their wide string views. The
      statistics and the dependency graph are not built yet.

  -mdt, --metadata_test
                               Test parser which only requests ParserRequireFlag::META_DATA. It prints every metadata spec
      description with its EventID and all entries of the layout: Name, NameFormat, Format and the
      Field names, and every metadata record received by OnMetaData with its EventID, the Name and
      Format of the layout of the EventID, MetaDataID, ThreadID, DataFormat, every field with its
      type and value, and the metadata string formatted with the layout Format.

  --all_samples
      Split the time range which -mv selects into -mvp equal segments and report the four points
      and the statistics of every segment.
)HELP">(*Log::GetSTDOutPrinter());

			Log::LogTo<Log::DefaultLogFormatter, LR"HELP(
  -f, --file <path>            The .utrace file to analyze.
  -o, --output <path>          Write the report into the file instead of the log.
  -a, --append <path>          Append the report to the file instead of the log, -a and -o can not
                               be used at the same time.
  -csv, --csv <path>           Write the report as CSV instead of the text report, for -es, -ms, -mv
                               and the default mode.
  -fs, --folded_stack <path>   Write the flame graph of -ef as a folded stack file: one call path
                               per line with the self time of the path in microseconds, prefixed
                               with ThreadName:<thread name>(<thread id>).
  -mlc, --max_location_count <count>
                               How many event locations -r reports, 0 for no limit, default is 256.
  -tx, --top_count <count>     How many occurrences -es reports in its top list, default is 5.
  -esr, --event_stat_sort <mode>
                               The order of the -es events: mean_duration, mean_exclude_time,
                               max_duration or max_exclude_time, default is max_duration.
  -meoc, --max_event_output_count <count>
                               How many events -es reports per query, ordered by -esr, 0 for no limit,
                               default is 10000.
  -mvc, --max_view_count <count>
                               How many of the longest stack trees -ed keeps, or each thread of -ef
                               keeps, default is 10.
                               Unlike -mnc and -md, 0 keeps no view at all, so the report is empty.
  -mnc, --max_node_count <count>
                               How many nodes of one reported tree -ed prints, 0 for no limit, the
                               nodes over it and the whole subtree behind them are left out and marked
                               with a single '... (Node Count Limit)', default is 100.
  -md, --max_depth <depth>     How deep one reported tree -ed is printed, 0 for no limit, the nodes
                               below the depth are marked with one '... (Depth Limit)' per level,
                               default is 8.
  -edf, --event_detail_filter  Print only the nodes whose event id is matched by the -ed query.
                               Omitted nodes are shown with '...' between two printed nodes and at
                               the edges of a printed subtree, marked '... (Not Matched)'. Off by
                               default.
  -msr, --memory_sort <name|mean|max>
                               The order of the rows of -ms: name is the order of the tracker and then
                               of the tag, mean and max put the largest value first, default is name.
  -mst, --max_tag_count <count>
                               How many statistics -ms prints, 0 for no limit, default is 0.
  -mvp, --max_point_count, --max_peak_count <count>
                               The largest number of extremum points which the Peak mode of -mv
                               prints, or the number of equal segments which the All mode splits the
                               time range into, 0 for no peak limit (All uses one segment), default
                               is 20.
  -mvs, --min_slope_ratio <ratio>
                               The Peak mode of -mv drops an extremum point whose absolute slope is
                               less than the largest absolute slope of the tag multiplied by this
                               ratio, between 0.0 and 1.0, default is 0.05.
  -xt, --exclude_top_count <count>
                               How many event names -ex prints, 0 for no limit, default is 50.
  -mrf, --max_record_frame <count>
                               How many of the longest GameThread frames the default mode keeps and
                               analyzes in detail, default is 10. Every frame still counts in the total
                               and the frame rate statistics; only these frames keep their event data.
  -metc, --max_exclude_time_count <count>
                               How many exclude time events its top lists keep, default is 30.
  -h, --help                   Print this help.
  -v, --version                Print the version of the tool.

  Restrictions, which the command line reports as an error instead of ignoring:
    -csv prints the report itself, so it can only be given with -es, -ces, -ms, -mv or the default mode,
    and it can not be used with -o or -a.
    -fs prints the flame graph itself, so it can only be given with -ef, and it can not be used
    with -o or -a either.
    -mt and -mtt can not be used at the same time.
    The modes are exclusive as well: only one of -r, -es, -ces, -ex, -ed, -ef, -ts, -cs, -ms, -mv, -mt,
    -mtt, -bm, -al and -mdt may be given.
)HELP">(*Log::GetSTDOutPrinter());
		}
	}

	// Whether the query carries a condition which the parser does not read. It is reported and ends the command: a
	// condition which a parser does not read is rejected instead of being ignored, so a query which was written for
	// another mode is reported instead of selecting more data than the caller expects. The mode and the option are only
	// used for the message.
	bool ReportRejectedQueryCondition(
		EventQuery const& query,
		QueryConditionFlag accepted,
		std::wstring_view mode,
		std::wstring_view option
	)
	{
		std::u8string error = CheckQueryCondition(query, accepted);
		if (error.empty())
		{
			return true;
		}

		std::wstring message;
		Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(error, std::back_inserter(message));
		Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"{} {} <query> : <{}>, use -h for detailed help">(
			mode,
			option,
			message
		);
		return false;
	}

	int HandleCommand(int argc, char* argv[], CommandLineSetting& setting)
	{
		GameThreadParser::Config config;
		EventSearchParser::Config search_config;
		EventStatisticParser::Config statistic_config;
		ExcludeStatisticParser::Config exclude_statistic_config;
		EventDetailParser::Config detail_config;
		EventFlameGraphParser::Config flame_config;
		ThreadSearchParser::Config thread_config;
		MemoryStatisticParser::Config memory_config;
		MemoryValueParser::Config memory_value_config;
		MemoryTagSearchParser::Config memory_tag_search_config;
		ContextSwitchStatisticParser::Config context_switch_config;
		BookMarksParser::Config book_marks_config;
		bool search_event = false;
		bool statistic_event = false;
		bool compressed_statistic_event = false;
		bool plain_statistic_event = false;
		bool statistic_exclude = false;
		// The CSV file is the format of two reports: the statistics of -es and the frames of the default mode. It names
		// the file which the report is written into itself, so it is not mixed with -o, and every other mode reports a
		// text which has no CSV form yet.
		std::optional<std::filesystem::path> csv_path;
		// Whether the flame graph of -ef is written into a folded stack file, the path is taken from -fs.
		bool folded_stack_event = false;
		bool detail_event = false;
		bool flame_event = false;
		bool search_thread = false;
		bool statistic_memory = false;
		bool statistic_memory_value = false;
		bool search_memory_tag = false;
		bool statistic_context_switch = false;
		bool search_book_marks = false;
		bool asset_loading = false;
		bool test_metadata = false;
		bool memory_value_all_samples = false;
		// Whether the report file is named by -o or by -a, the two can not be given at the same time.
		bool output_given = false;
		bool append_given = false;
		std::u8string path_buffer;

		for (std::size_t i = 1; i < argc; ++i)
		{
			std::string_view argv_string = argv[i];

			if (argv_string == "-h" || argv_string == "--help")
			{
				PrintGeneralHelp();
				return 1;
			}
			else if (argv_string == "-v" || argv_string == "--version")
			{
				// The version is reported with the name of the tool, so the output of the tools of the repository is told
				// apart by a script which reads it, and it is the version which this tool carries itself. It is written
				// without the prefix of the log, so the line is exactly what a script reads.
				OutputLog<L"UEBabyPramInsightFilter <{}>">(*Log::GetSTDOutPrinter(), version);
				return 1;
			}
			else if (argv_string == "-f" || argv_string == "--file")
			{
				if (i + 1 < argc)
				{
					path_buffer.clear();
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ path_buffer });
					std::filesystem::path sub_argv = path_buffer;

					if (std::filesystem::exists(sub_argv) && std::filesystem::is_regular_file(sub_argv))
					{
						setting.insight_path = std::move(sub_argv);
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-f --file <path> : <{}> is not an acceptable file, use -h for detailed help">(sub_argv.generic_wstring());
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -f --file, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-o" || argv_string == "--output")
			{
				if (i + 1 < argc)
				{
					path_buffer.clear();
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ path_buffer });
					setting.output_path = std::filesystem::path{ path_buffer };
					output_given = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -o --output, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-a" || argv_string == "--append")
			{
				if (i + 1 < argc)
				{
					path_buffer.clear();
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ path_buffer });
					setting.output_path = std::filesystem::path{ path_buffer };
					setting.append = true;
					append_given = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -a --append, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-r" || argv_string == "--regex")
			{
				if (i + 1 < argc)
				{
					std::string_view pattern = argv[i + 1];
					re2::RE2::Options options;
					// The error is reported below, re2 should not print it a second time.
					options.set_log_errors(false);
					auto matcher = std::make_shared<re2::RE2>(pattern, options);
					if (matcher->ok())
					{
						search_config.matcher = std::move(matcher);
						search_event = true;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-r --regex <regex> : <{}> is not an acceptable regex : <{}>, use -h for detailed help">(
							pattern,
							std::string_view{ matcher->error() }
						);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -r --regex, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-mlc" || argv_string == "--max_location_count")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						search_config.max_location_count = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mlc --max_location_count <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mlc --max_location_count, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-es" || argv_string == "--event_stat")
			{
				if (i + 1 < argc)
				{
					// The query is built from the argument, and the error of an unacceptable query is
					// reported here, so the parser only receives the queries which are ready to be
					// analyzed.
					std::u8string query_text;
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ query_text });
					auto query_result = ParseEventQuery(query_text);
					if (auto error = std::get_if<std::u8string>(&query_result); error != nullptr)
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(*error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-es --event_stat <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					// The parser reads the time and the thread conditions, a query which carries another condition is
					// rejected here, before the trace is read.
					auto& query = std::get<EventQuery>(query_result);
					if (!ReportRejectedQueryCondition(query, EventStatisticParser::AcceptedQueryCondition(), L"-es", L"--event_stat"))
					{
						return -1;
					}

					// The queries are accumulated, every one of them keeps its own statistics.
					statistic_config.queries.push_back(std::move(query));
					statistic_event = true;
					plain_statistic_event = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -es --event_stat, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-ces" || argv_string == "--compressed_event_stat")
			{
				if (i + 1 < argc)
				{
					std::u8string query_text;
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ query_text });
					auto query_result = ParseEventQuery(query_text);
					if (auto error = std::get_if<std::u8string>(&query_result); error != nullptr)
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(*error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ces --compressed_event_stat <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					auto& query = std::get<EventQuery>(query_result);
					if (!ReportRejectedQueryCondition(
						query,
						CompressedEventStatisticParser::AcceptedQueryCondition(),
						L"-ces",
						L"--compressed_event_stat"
					))
					{
						return -1;
					}

					statistic_config.queries.push_back(std::move(query));
					statistic_event = true;
					compressed_statistic_event = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -ces --compressed_event_stat, use -h for detailed help">();
					return -1;
				}
			}
			/*
			else if (argv_string == "-ex" || argv_string == "--exclude_stat")
			{
				if constexpr (!enable_exclude_statistic)
				{
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ex --exclude_stat is temporarily disabled, use -h for detailed help">();
					return -1;
				}

				if (i + 1 < argc)
				{
					if (statistic_exclude)
					{
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ex --exclude_stat accepts only one query, use -h for detailed help">();
						return -1;
					}

					std::u8string query_text;
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ query_text });
					auto query_result = ParseEventQuery(query_text);
					if (auto error = std::get_if<std::u8string>(&query_result); error != nullptr)
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(*error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ex --exclude_stat <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					auto& query = std::get<EventQuery>(query_result);
					if (!ReportRejectedQueryCondition(query, ExcludeStatisticParser::AcceptedQueryCondition(), L"-ex", L"--exclude_stat"))
					{
						return -1;
					}

					exclude_statistic_config.query = std::move(query);
					statistic_exclude = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -ex --exclude_stat, use -h for detailed help">();
					return -1;
				}
			}
			*/
			else if (argv_string == "-ed" || argv_string == "--event_detail")
			{
				if (i + 1 < argc)
				{
					// The query is built from the argument, and the error of an unacceptable query is
					// reported here, so the parser only receives a query which is ready to be analyzed.
					std::u8string query_text;
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ query_text });
					auto query_result = ParseEventQuery(query_text);
					if (auto error = std::get_if<std::u8string>(&query_result); error != nullptr)
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(*error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ed --event_detail <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					auto& query = std::get<EventQuery>(query_result);
					if (!ReportRejectedQueryCondition(query, EventDetailParser::AcceptedQueryCondition(), L"-ed", L"--event_detail"))
					{
						return -1;
					}

					// The detail parser keeps the stack trees which the query matches, only one query
					// is accepted by it, and the text is reported with the saved views.
					detail_config.query = std::move(query);
					detail_config.query_text = std::move(query_text);
					detail_event = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -ed --event_detail, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-ef" || argv_string == "--event_flame_graph")
			{
				if (i + 1 < argc)
				{
					// The query is built from the argument, and the error of an unacceptable query is
					// reported here, so the parser only receives a query which is ready to be analyzed.
					std::u8string query_text;
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ query_text });
					auto query_result = ParseEventQuery(query_text);
					if (auto error = std::get_if<std::u8string>(&query_result); error != nullptr)
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(*error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ef --event_flame_graph <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					auto& query = std::get<EventQuery>(query_result);
					if (!ReportRejectedQueryCondition(query, EventFlameGraphParser::AcceptedQueryCondition(), L"-ef", L"--event_flame_graph"))
					{
						return -1;
					}

					// The flame graph parser aggregates the stack trees which the query matches, only
					// one query is accepted by it, and the text is reported with the graph.
					flame_config.query = std::move(query);
					flame_config.query_text = std::move(query_text);
					flame_event = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -ef --event_flame_graph, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-ts" || argv_string == "--thread_search")
			{
				if (i + 1 < argc)
				{
					std::string_view pattern = argv[i + 1];
					re2::RE2::Options options;
					// The error is reported below, re2 should not print it a second time.
					options.set_log_errors(false);
					auto matcher = std::make_shared<re2::RE2>(pattern, options);
					if (matcher->ok())
					{
						// An empty pattern is accepted, the parser matches every thread with it.
						thread_config.matcher = std::move(matcher);
						search_thread = true;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ts --thread_search <regex> : <{}> is not an acceptable regex : <{}>, use -h for detailed help">(
							pattern,
							std::string_view{ matcher->error() }
						);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -ts --thread_search, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-cs" || argv_string == "--context_switch_stat")
			{
				if (i + 1 < argc)
				{
					// The query is built from the argument, and the chain and the conditions of the query are
					// checked here, so the parser only receives a query which it reads.
					std::u8string query_text;
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ query_text });
					auto query_result = ParseEventQuery(query_text);
					auto query_error = std::get_if<std::u8string>(&query_result);
					if (query_error != nullptr)
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(*query_error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-cs --context_switch_stat <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					auto& query = std::get<EventQuery>(query_result);
					std::u8string check_error = ContextSwitchStatisticParser::CheckQuery(query);
					if (!check_error.empty())
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(check_error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-cs --context_switch_stat <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					context_switch_config.query = std::move(query);
					context_switch_config.query_text = std::move(query_text);
					statistic_context_switch = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -cs --context_switch_stat, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-ms" || argv_string == "--memory_stat")
			{
				if (i + 1 < argc)
				{
					// The query is built from the argument, and the error of an unacceptable query is reported here, so the
					// parser only receives the queries which are ready to be analyzed.
					std::u8string query_text;
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ query_text });
					auto query_result = ParseEventQuery(query_text);
					if (auto error = std::get_if<std::u8string>(&query_result); error != nullptr)
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(*error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ms --memory_stat <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					// The memory parsers read the time and the tracker conditions, the thread condition belongs to the call
					// stacks, so a query which carries it is rejected here instead of counting every tracker.
					auto& query = std::get<EventQuery>(query_result);
					if (!ReportRejectedQueryCondition(query, MemoryStatisticParser::AcceptedQueryCondition(), L"-ms", L"--memory_stat"))
					{
						return -1;
					}

					// The queries are accumulated, every one of them keeps its own statistics.
					memory_config.queries.push_back(std::move(query));
					statistic_memory = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -ms --memory_stat, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-mv" || argv_string == "--memory_value")
			{
				if (i + 1 < argc)
				{
					// The query is read the same way as the query of -ms, and the error of an unacceptable one is reported
					// here as well.
					std::u8string query_text;
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ query_text });
					auto query_result = ParseEventQuery(query_text);
					if (auto error = std::get_if<std::u8string>(&query_result); error != nullptr)
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(*error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mv --memory_value <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					auto& query = std::get<EventQuery>(query_result);
					if (!ReportRejectedQueryCondition(query, MemoryValueParser::AcceptedQueryCondition(), L"-mv", L"--memory_value"))
					{
						return -1;
					}

					// The queries are accumulated, every one of them keeps its own time lines.
					memory_value_config.queries.push_back(std::move(query));
					statistic_memory_value = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mv --memory_value, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "--all_samples")
			{
				// The segmented mode, -mvp is the number of the segments.
				memory_value_config.mode = MemoryValueParser::PointMode::All;
				memory_value_all_samples = true;
			}
			else if (argv_string == "-mvp" || argv_string == "--max_point_count" || argv_string == "--max_peak_count")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						memory_value_config.max_point_count = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mvp --max_point_count <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mvp --max_point_count, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-mvs" || argv_string == "--min_slope_ratio")
			{
				if (i + 1 < argc)
				{
					double value = 0.0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value) && value >= 0.0 && value <= 1.0)
					{
						memory_value_config.min_slope_ratio = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mvs --min_slope_ratio <ratio> : <{}> is not a valid ratio in [0.0, 1.0], use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mvs --min_slope_ratio, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-msr" || argv_string == "--memory_sort")
			{
				if (i + 1 < argc)
				{
					std::string_view order = argv[i + 1];
					if (order == "name")
					{
						memory_config.sort = MemoryStatisticParser::SortKind::Name;
						++i;
					}
					else if (order == "mean")
					{
						memory_config.sort = MemoryStatisticParser::SortKind::Mean;
						++i;
					}
					else if (order == "max")
					{
						memory_config.sort = MemoryStatisticParser::SortKind::Max;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-msr --memory_sort <name|mean|max> : <{}> is not an acceptable order, use -h for detailed help">(order);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -msr --memory_sort, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-mst" || argv_string == "--max_tag_count")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						memory_config.max_tag_count = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mst --max_tag_count <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mst --max_tag_count, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-mt" || argv_string == "--memory_tag")
			{
				if (i + 1 < argc)
				{
					std::string_view pattern = argv[i + 1];
					re2::RE2::Options options;
					// The error is reported below, re2 should not print it a second time.
					options.set_log_errors(false);
					auto matcher = std::make_shared<re2::RE2>(pattern, options);
					if (matcher->ok())
					{
						if (memory_tag_search_config.kind == MemoryTagSearchParser::Kind::Tracker)
						{
							Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mt --memory_tag and -mtt --memory_tracker can not be used at the same time, use -h for detailed help">();
							return -1;
						}

						memory_tag_search_config.matcher = std::move(matcher);
						memory_tag_search_config.kind = MemoryTagSearchParser::Kind::All;
						search_memory_tag = true;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mt --memory_tag <regex> : <{}> is not an acceptable regex : <{}>, use -h for detailed help">(
							pattern,
							std::string_view{ matcher->error() }
						);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mt --memory_tag, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-mtt" || argv_string == "--memory_tracker")
			{
				if (i + 1 < argc)
				{
					if (search_memory_tag)
					{
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mt --memory_tag and -mtt --memory_tracker can not be used at the same time, use -h for detailed help">();
						return -1;
					}

					std::string_view pattern = argv[i + 1];
					re2::RE2::Options options;
					// The error is reported below, re2 should not print it a second time.
					options.set_log_errors(false);
					auto matcher = std::make_shared<re2::RE2>(pattern, options);
					if (matcher->ok())
					{
						// Only the memory trackers are searched, which is the spec of the LLM channel which produces the
						// snapshots, so the tags and the tag sets are left out of the report.
						memory_tag_search_config.matcher = std::move(matcher);
						memory_tag_search_config.kind = MemoryTagSearchParser::Kind::Tracker;
						search_memory_tag = true;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mtt --memory_tracker <regex> : <{}> is not an acceptable regex : <{}>, use -h for detailed help">(
							pattern,
							std::string_view{ matcher->error() }
						);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mtt --memory_tracker, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-bm" || argv_string == "--bookmarks")
			{
				if (i + 1 < argc)
				{
					// The query of a bookmark selects the event by its decoded text and by its time point, so only
					// the Time condition is read; the chain carries one element by the grammar.
					std::u8string query_text;
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ query_text });
					auto query_result = ParseEventQuery(query_text);
					if (auto error = std::get_if<std::u8string>(&query_result); error != nullptr)
					{
						std::wstring message;
						Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(*error, std::back_inserter(message));
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-bm --bookmarks <query> : <{}>, use -h for detailed help">(
							message
						);
						return -1;
					}

					auto& query = std::get<EventQuery>(query_result);
					if (!ReportRejectedQueryCondition(query, QueryConditionFlag::Time, L"-bm", L"--bookmarks"))
					{
						return -1;
					}

					book_marks_config.query = std::move(query);
					search_book_marks = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -bm --bookmarks, use -h for detailed help">();
					return -1;
				}
			}
			/*
			else if (argv_string == "-al" || argv_string == "--asset_loading")
			{
				if constexpr (!enable_asset_loading)
				{
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-al --asset_loading is temporarily disabled, use -h for detailed help">();
					return -1;
				}
				asset_loading = true;
			}
			*/
			else if (argv_string == "-mdt" || argv_string == "--metadata_test")
			{
				test_metadata = true;
			}
			else if (argv_string == "-xt" || argv_string == "--exclude_top_count")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						exclude_statistic_config.top_count = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-xt --exclude_top_count <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -xt --exclude_top_count, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-tx" || argv_string == "--top_count")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						statistic_config.top_count = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-tx --top_count <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -tx --top_count, use -h for detailed help">();
					return -1;
				}
			}
			else if (
				argv_string == "-meoc"
				|| argv_string == "--max_event_output_count"
				|| argv_string == "--max_output_count"
				)
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						statistic_config.max_output_count = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-meoc --max_event_output_count <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -meoc --max_event_output_count, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-esr" || argv_string == "--event_stat_sort")
			{
				if (i + 1 < argc)
				{
					std::string_view mode = argv[i + 1];
					if (mode == "mean_duration" || mode == "mean-duration")
					{
						statistic_config.sort_mode = EventStatisticParser::SortMode::MeanDuration;
					}
					else if (mode == "mean_exclude_time" || mode == "mean-exclude-time")
					{
						statistic_config.sort_mode = EventStatisticParser::SortMode::MeanExcludeTime;
					}
					else if (mode == "max_duration" || mode == "max-duration")
					{
						statistic_config.sort_mode = EventStatisticParser::SortMode::MaxDuration;
					}
					else if (mode == "max_exclude_time" || mode == "max-exclude-time")
					{
						statistic_config.sort_mode = EventStatisticParser::SortMode::MaxExcludeTime;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-esr --event_stat_sort <mode> : <{}> is not a valid mode, use mean_duration, mean_exclude_time, max_duration or max_exclude_time, use -h for detailed help">(mode);
						return -1;
					}
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -esr --event_stat_sort, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-csv" || argv_string == "--csv")
			{
				if (i + 1 < argc)
				{
					path_buffer.clear();
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ path_buffer });

					// The file is opened by the parser which owns the report when the report is written, so the path is
					// only stored here, and the parser which the path belongs to is decided after every option is read.
					// The error of a path which can not be opened is reported by that parser then.
					csv_path = std::filesystem::path{ path_buffer };
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -csv --csv, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-fs" || argv_string == "--folded_stack")
			{
				if (i + 1 < argc)
				{
					path_buffer.clear();
					Encode::STDInputEncoder<char8_t>::EncodeTo(argv[i + 1], std::back_insert_iterator{ path_buffer });

					// The file is opened by the flame graph parser when the graph is written, so the path is only stored
					// here, the error of a path which can not be opened is reported then.
					flame_config.folded_stack_path = std::filesystem::path{ path_buffer };
					folded_stack_event = true;
					++i;
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -fs --folded_stack, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-mvc" || argv_string == "--max_view_count")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						detail_config.max_view_count = value;
						flame_config.max_view_count = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mvc --max_view_count <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mvc --max_view_count, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-mnc" || argv_string == "--max_node_count")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						detail_config.max_node_count = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mnc --max_node_count <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mnc --max_node_count, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-md" || argv_string == "--max_depth")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						detail_config.max_depth = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-md --max_depth <depth> : <{}> is not a valid depth, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -md --max_depth, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-edf" || argv_string == "--event_detail_filter")
			{
				detail_config.filter_matched_events = true;
			}
			else if (argv_string == "-mrf" || argv_string == "--max_record_frame")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						config.max_record_frame = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mrf --max_record_frame <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -mrf --max_record_frame, use -h for detailed help">();
					return -1;
				}
			}
			else if (argv_string == "-metc" || argv_string == "--max_exclude_time_count")
			{
				if (i + 1 < argc)
				{
					std::size_t value = 0;
					std::string_view sub_argv = argv[i + 1];
					if (Format::DirectDeformat(sub_argv, value))
					{
						config.max_exclude_time_count = value;
						++i;
					}
					else {
						Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-metc --max_exclude_time_count <count> : <{}> is not a valid count, use -h for detailed help">(sub_argv);
						return -1;
					}
				}
				else {
					Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command -metc --max_exclude_time_count, use -h for detailed help">();
					return -1;
				}
			}
			else
			{
				Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"Unsupport command <{}>, use -h to see the available commands">(argv_string);
				return -1;
			}
		}

		// --all_samples is the mode of -mv, so it can not be given with another mode.
		if (memory_value_all_samples && !statistic_memory_value)
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"--all_samples can only be used with -mv --memory_value, use -h for detailed help">();
			return -1;
		}

		// -o replaces the file and -a keeps its previous content, so the report file is named by exactly one of them.
		if (output_given && append_given)
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-o --output and -a --append can not be used at the same time, use -h for detailed help">();
			return -1;
		}

		// The CSV file is the format of four reports: the statistics of -es, the statistics and the time lines of the memory
		// tags of -ms and -mv, and the frames of the default mode, which is the mode of no other option. The file names
		// itself, so it is not mixed with -o or -a.
		// The asset loading mode prints raw callback lines, so it has no CSV form either.
		if (csv_path)
		{
			if (statistic_event)
			{
				statistic_config.csv_path = std::move(*csv_path);
				csv_path.reset();
			}
			else if (statistic_memory)
			{
				memory_config.csv_path = std::move(*csv_path);
				csv_path.reset();
			}
			else if (statistic_memory_value)
			{
				memory_value_config.csv_path = std::move(*csv_path);
				csv_path.reset();
			}
			else if (!search_event && !detail_event && !flame_event && !search_thread && !search_memory_tag && !statistic_memory && !statistic_memory_value && !statistic_context_switch && !search_book_marks && !statistic_exclude && !asset_loading)
			{
				config.csv_path = std::move(*csv_path);
				csv_path.reset();
			}
			else
			{
				Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-csv --csv can only be used with -es --event_stat, -ms --memory_stat, -mv --memory_value or the default mode, use -h for detailed help">();
				return -1;
			}

			if (!setting.output_path.empty())
			{
				Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-csv --csv and -o --output or -a --append can not be used at the same time, use -h for detailed help">();
				return -1;
			}
		}

		// The folded stack file is the format of the flame graph, so it is only accepted with -ef, and it names the file
		// which the graph is written into itself, so it is not mixed with -o.
		if (folded_stack_event && !flame_event)
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-fs --folded_stack can only be used with -ef --event_flame_graph, use -h for detailed help">();
			return -1;
		}

		if (folded_stack_event && !setting.output_path.empty())
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-fs --folded_stack and -o --output or -a --append can not be used at the same time, use -h for detailed help">();
			return -1;
		}

		if (statistic_event && search_event)
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-r --regex and -es --event_stat can not be used at the same time, use -h for detailed help">();
			return -1;
		}

		if (plain_statistic_event && compressed_statistic_event)
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-es --event_stat and -ces --compressed_event_stat can not be used at the same time, use -h for detailed help">();
			return -1;
		}

		if (detail_event && (search_event || statistic_event))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ed --event_detail can not be used with -r --regex or -es --event_stat, use -h for detailed help">();
			return -1;
		}

		if (flame_event && (search_event || statistic_event || detail_event || statistic_memory || statistic_memory_value || search_memory_tag || search_book_marks))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ef --event_flame_graph can not be used with -r --regex, -es --event_stat, -ed --event_detail, -ms --memory_stat, -mv --memory_value, -mt --memory_tag or -bm --bookmarks, use -h for detailed help">();
			return -1;
		}

		if (search_thread && (search_event || statistic_event || detail_event || flame_event || statistic_memory || statistic_memory_value || search_memory_tag || search_book_marks))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ts --thread_search can not be used with -r --regex, -es --event_stat, -ed --event_detail, -ef --event_flame_graph, -ms --memory_stat, -mv --memory_value, -mt --memory_tag or -bm --bookmarks, use -h for detailed help">();
			return -1;
		}

		if (statistic_memory && (search_event || statistic_event || detail_event || flame_event || search_thread || statistic_memory_value || search_memory_tag || search_book_marks))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ms --memory_stat can not be used with -r --regex, -es --event_stat, -ed --event_detail, -ef --event_flame_graph, -ts --thread_search, -mv --memory_value, -mt --memory_tag or -bm --bookmarks, use -h for detailed help">();
			return -1;
		}

		if (statistic_memory_value && (search_event || statistic_event || detail_event || flame_event || search_thread || statistic_memory || search_memory_tag || search_book_marks))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mv --memory_value can not be used with -r --regex, -es --event_stat, -ed --event_detail, -ef --event_flame_graph, -ts --thread_search, -ms --memory_stat, -mt --memory_tag or -bm --bookmarks, use -h for detailed help">();
			return -1;
		}

		if (search_memory_tag && (search_event || statistic_event || detail_event || flame_event || search_thread || statistic_memory || statistic_memory_value || statistic_context_switch || search_book_marks))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mt --memory_tag can not be used with -r --regex, -es --event_stat, -ed --event_detail, -ef --event_flame_graph, -ts --thread_search, -ms --memory_stat, -mv --memory_value, -cs --context_switch_stat or -bm --bookmarks, use -h for detailed help">();
			return -1;
		}

		if (statistic_context_switch && (search_event || statistic_event || detail_event || flame_event || search_thread || statistic_memory || statistic_memory_value || search_memory_tag || search_book_marks))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-cs --context_switch_stat can not be used with -r --regex, -es --event_stat, -ed --event_detail, -ef --event_flame_graph, -ts --thread_search, -ms --memory_stat, -mv --memory_value, -mt --memory_tag or -bm --bookmarks, use -h for detailed help">();
			return -1;
		}

		if (search_book_marks && (search_event || statistic_event || detail_event || flame_event || search_thread || statistic_memory || statistic_memory_value || search_memory_tag || statistic_context_switch || statistic_exclude))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-bm --bookmarks can not be used with another report mode, use -h for detailed help">();
			return -1;
		}

		if (statistic_exclude && (search_event || statistic_event || detail_event || flame_event || search_thread || statistic_memory || statistic_memory_value || search_memory_tag || statistic_context_switch || search_book_marks))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-ex --exclude_stat can not be used with another report mode, use -h for detailed help">();
			return -1;
		}

		if (asset_loading && (search_event || statistic_event || detail_event || flame_event || search_thread || statistic_memory || statistic_memory_value || search_memory_tag || statistic_context_switch || search_book_marks || statistic_exclude))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-al --asset_loading can not be used with another report mode, use -h for detailed help">();
			return -1;
		}

		if (test_metadata && (search_event || statistic_event || detail_event || flame_event || search_thread || statistic_memory || statistic_memory_value || search_memory_tag || statistic_context_switch || search_book_marks || statistic_exclude || asset_loading))
		{
			Log::Log<CommandLineLogCategory, Log::LogLevel::Error, L"-mdt --metadata_test can not be used with another report mode, use -h for detailed help">();
			return -1;
		}

		if (search_thread)
		{
			setting.parser = std::make_unique<ThreadSearchParser>(std::move(thread_config));
		}
		else if (statistic_exclude)
		{
			setting.parser = std::make_unique<ExcludeStatisticParser>(std::move(exclude_statistic_config));
		}
		else if (flame_event)
		{
			setting.parser = std::make_unique<EventFlameGraphParser>(std::move(flame_config));
		}
		else if (detail_event)
		{
			setting.parser = std::make_unique<EventDetailParser>(std::move(detail_config));
		}
		else if (search_book_marks)
		{
			setting.parser = std::make_unique<BookMarksParser>(std::move(book_marks_config));
		}
		else if (search_memory_tag)
		{
			setting.parser = std::make_unique<MemoryTagSearchParser>(std::move(memory_tag_search_config));
		}
		else if (statistic_memory_value)
		{
			setting.parser = std::make_unique<MemoryValueParser>(std::move(memory_value_config));
		}
		else if (statistic_memory)
		{
			setting.parser = std::make_unique<MemoryStatisticParser>(std::move(memory_config));
		}
		else if (statistic_context_switch)
		{
			setting.parser = std::make_unique<ContextSwitchStatisticParser>(std::move(context_switch_config));
		}
		else if (statistic_event)
		{
			if (compressed_statistic_event)
			{
				setting.parser = std::make_unique<CompressedEventStatisticParser>(std::move(statistic_config));
			}
			else
			{
				setting.parser = std::make_unique<EventStatisticParser>(std::move(statistic_config));
			}
		}
		else if (search_event)
		{
			setting.parser = std::make_unique<EventSearchParser>(std::move(search_config));
		}
		else if (test_metadata)
		{
			setting.parser = std::make_unique<MetaDataTestParser>();
		}
		else if (asset_loading)
		{
			setting.parser = std::make_unique<AssetLoadingParser>();
		}
		else {
			setting.parser = std::make_unique<GameThreadParser>(config);
		}

		return 0;
	}
}
