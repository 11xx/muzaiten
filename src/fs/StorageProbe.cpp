#include "fs/StorageProbe.h"

#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include <pthread.h>

struct StorageProbe::Question {
    std::mutex mutex;
    std::condition_variable answered;
    std::optional<PathResolution> answer;
};

std::optional<PathResolution> StorageProbe::resolve(PathResolver resolver, std::string path, PathUse use)
{
    if (m_outstanding) {
        std::scoped_lock lock(m_outstanding->mutex);
        if (!m_outstanding->answer) return std::nullopt;
    }
    m_outstanding.reset();
    auto question = std::make_shared<Question>();
    try {
        std::thread([question, resolver, path, use] {
            ::pthread_setname_np(::pthread_self(), "mzt-path-check");
            auto answer = resolver.resolveLocalPath(path, use);
            {
                std::scoped_lock lock(question->mutex);
                question->answer = std::move(answer);
            }
            question->answered.notify_all();
        }).detach();
    } catch (const std::system_error &) {
        return resolver.resolveLocalPath(path, use);
    }
    std::unique_lock lock(question->mutex);
    if (question->answered.wait_for(lock, kPrompt, [&] { return question->answer.has_value(); }))
        return std::move(question->answer);
    lock.unlock();
    m_outstanding = std::move(question);
    return std::nullopt;
}
