module;

export module UEBabyPramInsightParserCommon;

import std;

export namespace UEBabyPram::InsightParser
{
	struct EventID
	{
		std::uint32_t id = std::numeric_limits<std::uint32_t>::max();
		operator bool() const { return id != std::numeric_limits<std::uint32_t>::max(); }
		std::strong_ordering operator<=>(EventID const&) const = default;
		bool operator==(EventID const&) const = default;
	};

	struct ThreadID
	{
		std::uint32_t id = std::numeric_limits<std::uint32_t>::max();
		operator bool() const { return id != std::numeric_limits<std::uint32_t>::max(); }
		std::strong_ordering operator<=>(ThreadID const&) const = default;
		bool operator==(ThreadID const&) const = default;
	};

	struct ThreadSystemID
	{
		std::uint32_t id = std::numeric_limits<std::uint32_t>::max();
		operator bool() const { return id != std::numeric_limits<std::uint32_t>::max(); }
		std::strong_ordering operator<=>(ThreadSystemID const&) const = default;
		bool operator==(ThreadSystemID const&) const = default;
	};

	// The id of a memory tag, 0 is the invalid id and also the parent id of a tag which has no parent,
	// which is what the memory model of the trace services uses.
	struct MemoryTagId
	{
		std::int64_t id = 0;
		operator bool() const { return id != 0; }
		std::strong_ordering operator<=>(MemoryTagId const&) const = default;
		bool operator==(MemoryTagId const&) const = default;
	};

	// The id of a memory tracker, -1 is the invalid id.
	struct MemoryTrackerId
	{
		std::int32_t id = -1;
		operator bool() const { return id != -1; }
		std::strong_ordering operator<=>(MemoryTrackerId const&) const = default;
		bool operator==(MemoryTrackerId const&) const = default;
	};

	// The id of a memory tag set, -1 is the invalid id.
	struct MemoryTagSetId
	{
		std::int32_t id = -1;
		operator bool() const { return id != -1; }
		std::strong_ordering operator<=>(MemoryTagSetId const&) const = default;
		bool operator==(MemoryTagSetId const&) const = default;
	};

	struct BookMarksId
	{
		std::uint64_t id = std::numeric_limits<std::uint64_t>::max();
		operator bool() const { return id != std::numeric_limits<std::uint64_t>::max(); }
		std::strong_ordering operator<=>(BookMarksId const&) const = default;
		bool operator==(BookMarksId const&) const = default;
	};

	// The ids of the async loading trace: the trace reports the addresses of the async package, the
	// linker and the class info, and the id of an IO dispatcher batch. The invalid id is the max value.
	struct AsyncPackageID
	{
		std::uint64_t id = std::numeric_limits<std::uint64_t>::max();
		operator bool() const { return id != std::numeric_limits<std::uint64_t>::max(); }
		std::strong_ordering operator<=>(AsyncPackageID const&) const = default;
		bool operator==(AsyncPackageID const&) const = default;
	};

	struct LinkerID
	{
		std::uint64_t id = std::numeric_limits<std::uint64_t>::max();
		operator bool() const { return id != std::numeric_limits<std::uint64_t>::max(); }
		std::strong_ordering operator<=>(LinkerID const&) const = default;
		bool operator==(LinkerID const&) const = default;
	};

	struct ClassInfoID
	{
		std::uint64_t id = std::numeric_limits<std::uint64_t>::max();
		operator bool() const { return id != std::numeric_limits<std::uint64_t>::max(); }
		std::strong_ordering operator<=>(ClassInfoID const&) const = default;
		bool operator==(ClassInfoID const&) const = default;
	};

	struct BatchID
	{
		std::uint64_t id = std::numeric_limits<std::uint64_t>::max();
		operator bool() const { return id != std::numeric_limits<std::uint64_t>::max(); }
		std::strong_ordering operator<=>(BatchID const&) const = default;
		bool operator==(BatchID const&) const = default;
	};

	using DurationSec = std::chrono::duration<double, std::ratio<1, 1>>;

	// The options which every PMR pool of the insight parser uses. With the default pool_options the
	// MSVC STL also pools very large allocations and grows its chunks by doubling them, which keeps
	// committed private memory far above the memory which is actually live. The large blocks bypass
	// the pool, so they are returned to the upstream resource as soon as they are freed.
	inline constexpr std::pmr::pool_options DefaultPoolOptions{
		1024,
		64 * 1024
	};

	// A time point (or duration) which is displayed as "<minutes>m<seconds>s",
	// e.g. 90.5 seconds is displayed as "1m30.500000s".
	struct DisplayTimePoint
	{
		std::chrono::minutes minutes = std::chrono::minutes::zero();
		DurationSec seconds = DurationSec::zero();
		DisplayTimePoint(DurationSec duration);
	};

}

export namespace std
{
	template<>
	struct hash<UEBabyPram::InsightParser::EventID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::EventID key) const { return key.id; }
	};

	template<>
	struct hash<UEBabyPram::InsightParser::ThreadID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::ThreadID key) const { return key.id; }
	};

	template<>
	struct hash<UEBabyPram::InsightParser::ThreadSystemID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::ThreadSystemID key) const { return key.id; }
	};

	template<>
	struct hash<UEBabyPram::InsightParser::AsyncPackageID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::AsyncPackageID key) const { return key.id; }
	};

	template<>
	struct hash<UEBabyPram::InsightParser::LinkerID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::LinkerID key) const { return key.id; }
	};

	template<>
	struct hash<UEBabyPram::InsightParser::ClassInfoID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::ClassInfoID key) const { return key.id; }
	};

	template<>
	struct hash<UEBabyPram::InsightParser::BatchID>
	{
		std::size_t operator()(UEBabyPram::InsightParser::BatchID key) const { return key.id; }
	};

	// Format a DisplayTimePoint as "[minutes]m[seconds]s", where the minutes are printed
	// as an integer and the seconds are printed with 6 digits after the decimal point,
	// i.e. the output looks like "1m30.500000s". No format spec is accepted.
	template<typename CharT>
	struct formatter<UEBabyPram::InsightParser::DisplayTimePoint, CharT>
	{
		constexpr auto parse(std::basic_format_parse_context<CharT>& parse_context)
		{
			if (*parse_context.begin() == static_cast<CharT>('}'))
				return parse_context.begin();
			throw std::format_error("std::formatter<UEBabyPram::InsightParser::DisplayTimePoint> does not accept any format spec");
		}

		template<typename FormatContext>
		auto format(UEBabyPram::InsightParser::DisplayTimePoint time_point, FormatContext& format_context) const
		{
			if constexpr (std::is_same_v<CharT, char>)
			{
				return std::format_to(
					format_context.out(), "{:}m{:.6f}s",
					time_point.minutes.count(), time_point.seconds.count()
				);
			}
			else
			{
				return std::format_to(
					format_context.out(), L"{:}m{:.6f}s",
					time_point.minutes.count(), time_point.seconds.count()
				);
			}
		}
	};
}
