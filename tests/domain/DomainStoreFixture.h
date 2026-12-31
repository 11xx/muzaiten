#pragma once

#include "domain/CoreSql.h"
#include "domain/CoreStore.h"
#include "domain/GenerationLease.h"
#include "domain/HistoryStore.h"
#include "domain/HistorySchema.h"

#include <chrono>
#include <thread>

namespace muzaiten::domain {

// Direct store access for schema/admission oracles. Production mutation
// callers go through DomainCoordinator.
struct DomainStoreFixture {
    static CoreResult<CoreStore> open(const CorePath &path, CoreOpen mode)
    {
        if (mode == CoreOpen::ReadSnapshot) return CoreStore::open(path);
        return detail::storeResult([&] {
            auto lease = acquire(path, mode == CoreOpen::Initialize);
            auto store = detail::checkedResult(CoreStore::open(path, mode, lease));
            lease->publishReaders();
            return store;
        });
    }

    static CoreResult<HistoryStore> open(const HistoryPath &path, HistoryOpen mode)
    {
        if (mode == HistoryOpen::ReadSnapshot) return HistoryStore::open(path);
        return detail::storeResult([&] {
            const bool fresh = mode == HistoryOpen::InitializePair;
            std::optional<CoreInstallation> partner;
            if (!fresh) {
                const auto header = detail::readDiskHeader(path.file);
                if (!header || header->empty) detail::fail(CoreErrorCode::Unopened, "History is incomplete");
                if (header->application != detail::historyApplicationId)
                    detail::fail(CoreErrorCode::WrongApplication, "File belongs to another SQLite application");
                // This History-only oracle never writes to Core.
                partner = detail::checkedResult(detail::checkedResult(CoreStore::open(path.core)).installation());
            }
            auto lease = acquire(path.core, fresh);
            std::optional<CoreStore> core;
            if (fresh) {
                core.emplace(detail::checkedResult(CoreStore::open(path.core, CoreOpen::Initialize, lease, true)));
                partner = detail::checkedResult(core->installation());
            }
            auto history = detail::checkedResult(HistoryStore::open(path, mode, lease, &*partner));
            lease->publishReaders();
            return history;
        });
    }

    static auto accept(CoreStore &store, const CatalogueBatch &batch, const std::function<bool()> &stop = {})
    {
        return store.accept(batch, stop);
    }

    static auto trust(CoreStore &store, std::string_view origin, UserTrust decision)
    {
        return store.setUserTrust(origin, decision);
    }

    static auto accept(HistoryStore &store, const HistoryBatch &batch, const std::function<bool()> &stop = {})
    {
        return store.accept(batch, stop);
    }

    static auto append(HistoryStore &store, const NativeListen &listen, const std::function<bool()> &stop = {})
    {
        return store.append(listen, stop);
    }

    static CoreResult<bool> hasUnbackfilledFileSummaries(const CoreStore &store)
    {
        return store.hasUnbackfilledFileSummaries();
    }

private:
    // Concurrent receipt probes model callers resubmitting after a typed
    // contention refusal. The production acquisition itself never waits.
    static std::shared_ptr<detail::GenerationLease> acquire(const CorePath &path, bool initialize)
    {
        for (int attempt = 0;; ++attempt) {
            try {
                return detail::GenerationLease::acquire(path, initialize);
            } catch (const detail::Failure &failure) {
                if (failure.error.code != CoreErrorCode::Busy || attempt == 100) throw;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
};
}
