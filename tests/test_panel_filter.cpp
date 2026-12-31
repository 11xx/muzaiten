#include "NativeTest.h"
#include "search/PanelFilter.h"
#include "search/fold/Fold.h"

using Search::PanelFilter;

class TestPanelFilter final {
public:
    NT_SUITE(TestPanelFilter)
        NT_CASE(emptyFilterKeepsEverything)
        NT_CASE(everyWordMustOccurSomewhere)
        NT_CASE(ignoresCaseAndAccents)
        NT_CASE(readsOtherScripts)
        NT_CASE(matchesFieldsThatAreFoldedAlready)
        NT_CASE(aWordNeverSpansTwoFields)
    NT_END_SUITE()

    void emptyFilterKeepsEverything()
    {
        NT_VERIFY(PanelFilter("").isEmpty());
        NT_VERIFY(PanelFilter(" \t\xE3\x80\x80").isEmpty()); // an ideographic space
        NT_VERIFY(PanelFilter("").matches({"River"}));
        NT_VERIFY(PanelFilter("").matchesFolded({"river"}));
        NT_VERIFY(PanelFilter("").matches({}));
    }

    void everyWordMustOccurSomewhere()
    {
        NT_VERIFY(PanelFilter("velmor silver").matches({"Silver Road", "Velmor Kadra"}));
        NT_VERIFY(PanelFilter("  road   silver ").matches({"Silver Road", "Velmor Kadra"}));
        NT_VERIFY(PanelFilter("silver road").matches({"Silver Road"}));
        NT_VERIFY(!PanelFilter("velmor glass").matches({"Silver Road", "Velmor Kadra"}));
        NT_VERIFY(!PanelFilter("silver").matches({}));
    }

    void ignoresCaseAndAccents()
    {
        NT_VERIFY(PanelFilter("BJORN").matches({"Björn Åsk"}));
        NT_VERIFY(PanelFilter("björn ask").matches({"Björn Åsk"}));
        NT_VERIFY(PanelFilter("Björn").matches({"Bjorn"}));
    }

    void readsOtherScripts()
    {
        NT_VERIFY(PanelFilter("東京").matches({"東京"}));
        NT_VERIFY(!PanelFilter("tokyo").matches({"東京"}));
        NT_VERIFY(PanelFilter("tokyo").matches({"東京"}, PanelFilter::Readings::All));
        NT_VERIFY(!PanelFilter("osaka").matches({"東京"}, PanelFilter::Readings::All));
    }

    void matchesFieldsThatAreFoldedAlready()
    {
        const std::string title = Search::Fold::foldSegments("東京");
        NT_VERIFY(PanelFilter("tokyo velmor").matchesFolded({title, "velmor kadra"}));
        NT_VERIFY(!PanelFilter("tokyo glass").matchesFolded({title, "velmor kadra"}));
    }

    void aWordNeverSpansTwoFields()
    {
        NT_VERIFY(!PanelFilter("roadvelmor").matches({"Silver Road", "Velmor Kadra"}));
    }
};

NT_MAIN(TestPanelFilter)
