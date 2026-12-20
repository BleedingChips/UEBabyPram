module UEBabyPramInsightParserCommon;

import std;

namespace UEBabyPram::InsightParser
{
	DisplayTimePoint::DisplayTimePoint(DurationSec duration)
	{
		minutes = std::chrono::duration_cast<std::chrono::minutes>(duration);
		seconds = duration - minutes;
	}
}
