#include "NativeTest.h"
#include "app/AutomaticBackup.h"

#include <algorithm>
#include <chrono>
#include <vector>

using namespace std::chrono_literals;
using Time = AutomaticBackup::Time;

class AutomaticBackupTest {
public:
    NT_SUITE(AutomaticBackupTest)
        NT_CASE(keepsAWeekOfDaysAndAMonthOfWeeks)
        NT_CASE(keepsWhatThereIsAfterALongBreak)
        NT_CASE(keepsTheNewestOfADay)
        NT_CASE(isDueOnceADay)
        NT_CASE(aWrongClockDoesNotStopBackups)
    NT_END_SUITE()

    void keepsAWeekOfDaysAndAMonthOfWeeks()
    {
        // Tidied up after every backup, as the player does it.
        std::vector<Time> made;
        for (int day = 0; day < 100; ++day) {
            made.push_back(start + day * 24h);
            made = AutomaticBackup::kept(made);
            NT_VERIFY(made.size() <= 12);
        }
        const auto today = made.back();
        NT_COMPARE(today, start + 99 * 24h);
        for (int day = 0; day < 7; ++day) NT_VERIFY(std::ranges::contains(made, today - day * 24h));
        // The oldest one reaches back at least three weeks.
        NT_VERIFY(made.front() <= today - 21 * 24h);
        NT_VERIFY(made.front() > today - 29 * 24h);
    }

    void keepsWhatThereIsAfterALongBreak()
    {
        const std::vector<Time> made{start, start + 24h, start + 48h, start + 300 * 24h};
        NT_COMPARE(AutomaticBackup::kept(made), made);
    }

    void keepsTheNewestOfADay()
    {
        const auto kept = AutomaticBackup::kept({start + 3h, start, start + 1h});
        NT_COMPARE(kept, std::vector<Time>{start + 3h});
    }

    void isDueOnceADay()
    {
        NT_VERIFY(AutomaticBackup::due({}, start));
        NT_VERIFY(!AutomaticBackup::due({start}, start));
        NT_VERIFY(!AutomaticBackup::due({start}, start + 24h - 1s));
        NT_VERIFY(AutomaticBackup::due({start}, start + 24h));
    }

    void aWrongClockDoesNotStopBackups()
    {
        NT_VERIFY(AutomaticBackup::due({start + 10 * 365 * 24h}, start));
        NT_VERIFY(!AutomaticBackup::due({start + 1h}, start));
    }

private:
    static constexpr Time start{std::chrono::sys_days{std::chrono::year{2026} / 3 / 4} + 10h};
};

NT_MAIN(AutomaticBackupTest)
