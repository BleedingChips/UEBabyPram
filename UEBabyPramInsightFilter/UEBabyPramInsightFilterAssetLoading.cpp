module;

#include <cassert>

module UEBabyPramInsightFilterAssetLoading;

import UEBabyPramInsightFilterParser;
import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightFilter
{
	using namespace InsightParser;

	namespace
	{
		// The printer appends every formatted line into the report string of the parser. The report is
		// written by PrintToLog() into the printer which the command line selected, so the loader events
		// use the same output path as the other parsers.
		struct AssetLoadingReportPrinter : public Potato::Log::LogPrinter
		{
			explicit AssetLoadingReportPrinter(std::pmr::wstring& in_report)
				: report(in_report)
			{
			}

			virtual void Print(
				Potato::Log::FormatedSystemTime,
				Potato::Log::LogLevel,
				std::pmr::wstring const& message
			) override
			{
				report += message;
			}

			virtual void AddLogPrinterRef() const override {}
			virtual void SubLogPrinterRef() const override {}

			std::pmr::wstring& report;
		};
	}

	AssetLoadingParser::AssetLoadingParser(Config config)
		: resource(InsightParser::DefaultPoolOptions, config.resource)
		, report(&resource)
	{
	}

	bool AssetLoadingParser::IsParserRequired(ParserRequireFlag flag) const
	{
		return flag == InsightParser::ParserRequireFlag::LOADING;
	}

	bool AssetLoadingParser::PrintToLog(Potato::Log::LogPrinter& printer)
	{
		OutputLog<L"AssetLoadingParser Output:">(printer);
		OutputLog<L"{}">(printer, std::wstring_view{ report });
		return true;
	}

	void AssetLoadingParser::OnLoadingAsyncState(DurationSec time, UEBabyPram::InsightParser::LoadingAsyncState state)
	{
		std::wstring_view state_name;
		switch (state)
		{
		case LoadingAsyncState::Started:
			state_name = L"StartAsyncLoading";
			break;
		case LoadingAsyncState::Suspended:
			state_name = L"SuspendAsyncLoading";
			break;
		case LoadingAsyncState::Resumed:
			state_name = L"ResumeAsyncLoading";
			break;
		default:
			state_name = L"UnknownAsyncLoading";
			break;
		}

		AssetLoadingReportPrinter printer{ report };
		Potato::Log::LogTo<L"    [{}] time={:.6f}s">(printer, state_name, time.count());
	}

	void AssetLoadingParser::OnPackageSummary(
		AsyncPackageID package,
		LinkerID linker,
		std::wstring_view name,
		std::uint32_t total_header_size,
		std::uint32_t import_count,
		std::uint32_t export_count,
		std::int32_t priority
	)
	{
		AssetLoadingReportPrinter printer{ report };
		Potato::Log::LogTo<L"    [PackageSummary] package={} linker={} name=<{}> total_header_size={} import_count={} export_count={} priority={}">(
			printer,
			package.id,
			linker.id,
			name,
			total_header_size,
			import_count,
			export_count,
			priority
		);
	}

	void AssetLoadingParser::OnLoadingLinkerState(LinkerID linker, UEBabyPram::InsightParser::LoadingLinkerState state)
	{
		std::wstring_view state_name;
		switch (state)
		{
		case LoadingLinkerState::New:
			state_name = L"NewLinker";
			break;
		case LoadingLinkerState::Destroyed:
			state_name = L"DestroyLinker";
			break;
		default:
			state_name = L"UnknownLinker";
			break;
		}

		AssetLoadingReportPrinter printer{ report };
		Potato::Log::LogTo<L"    [{}] linker={}">(printer, state_name, linker.id);
	}

	void AssetLoadingParser::OnLoadingClassInfo(ClassInfoID class_info, std::wstring_view class_name)
	{
		AssetLoadingReportPrinter printer{ report };
		Potato::Log::LogTo<L"    [ClassInfo] class_info={} class_name=<{}>">(
			printer,
			class_info.id,
			class_name
		);
	}

	void AssetLoadingParser::OnLoadingBatchState(BatchID batch_id, DurationSec time, std::uint64_t total_size, UEBabyPram::InsightParser::LoadingBatchState state)
	{
		AssetLoadingReportPrinter printer{ report };
		switch (state)
		{
		case LoadingBatchState::Issued:
			Potato::Log::LogTo<L"    [BatchIssued] batch={} time={:.6f}s">(printer, batch_id.id, time.count());
			break;
		case LoadingBatchState::Resolved:
			Potato::Log::LogTo<L"    [BatchResolved] batch={} time={:.6f}s total_size={}">(
				printer,
				batch_id.id,
				time.count(),
				total_size
			);
			break;
		default:
			Potato::Log::LogTo<L"    [UnknownBatchState] batch={} time={:.6f}s total_size={}">(
				printer,
				batch_id.id,
				time.count(),
				total_size
			);
			break;
		}
	}
}
