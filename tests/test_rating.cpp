#include "NativeTest.h"
#include "core/Rating.h"

class RatingTest final {
public:
    NT_SUITE(RatingTest)
        NT_CASE(normalizesToHalfStarBuckets)
        NT_CASE(validatesStoredValues)
    NT_END_SUITE()

    void normalizesToHalfStarBuckets();
    void validatesStoredValues();
};

void RatingTest::normalizesToHalfStarBuckets()
{
    NT_COMPARE(Rating::normalized0To100(-10), Rating::unset);
    NT_COMPARE(Rating::normalized0To100(0), 0);
    NT_COMPARE(Rating::normalized0To100(4), 0);
    NT_COMPARE(Rating::normalized0To100(5), 10);
    NT_COMPARE(Rating::normalized0To100(96), 100);
    NT_COMPARE(Rating::normalized0To100(120), 100);
}

void RatingTest::validatesStoredValues()
{
    NT_VERIFY(Rating::isValidStoredValue(Rating::unset));
    NT_VERIFY(Rating::isValidStoredValue(0));
    NT_VERIFY(Rating::isValidStoredValue(100));
    NT_VERIFY(!Rating::isValidStoredValue(95));
    NT_VERIFY(!Rating::isValidStoredValue(110));
}

NT_MAIN(RatingTest)
