#include "extensions/ExtensionTypes.h"
#include "player/MediaResolver.h"

#include <type_traits>

static_assert(std::is_same_v<decltype(PlayableSource::representation), StreamRepresentation>);
static_assert(std::is_same_v<decltype(ExtensionStatus::streamingCapacity), ExtensionStreamingCapacity>);
static_assert(static_cast<int>(ResolvePurpose::Prefetch) > static_cast<int>(ResolvePurpose::Revalidate));

int main()
{
    return 0;
}
