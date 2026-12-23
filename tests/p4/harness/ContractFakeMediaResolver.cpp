#include "harness/ContractFakeMediaResolver.h"

#include "core/MediaRef.h"

namespace muzaiten::p4 {

Async::RequestId ContractFakeMediaResolver::resolve(const Track &track, ResolvePurpose purpose, Done done)
{
    return resolve(track, purpose, QualityPolicy{}, std::move(done), 0);
}

Async::RequestId ContractFakeMediaResolver::resolve(const Track &track, ResolvePurpose purpose,
                                                    const QualityPolicy &policy, Done done,
                                                    std::uint64_t timingAttempt)
{
    const Async::RequestId id = ++m_nextRequestId;
    resolveRequests.push_back({id, track, purpose, policy, timingAttempt, std::move(done), false});
    if (autoResolve) {
        completeResolve(id);
    }
    return id;
}

void ContractFakeMediaResolver::cancel(Async::RequestId request)
{
    cancelledRequests.insert(request);
}

bool ContractFakeMediaResolver::requiresPlaybackAdmission(const Track &track) const
{
    return requireAdmission && track.hasServiceSource();
}

void ContractFakeMediaResolver::admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done)
{
    admissionRequests.push_back({event, std::move(done), false});
    if (!holdAdmissions) {
        completeAdmission(static_cast<int>(admissionRequests.size()) - 1, true);
    }
}

bool ContractFakeMediaResolver::sourceIsCurrent(const PlayableSource &) const
{
    return m_sourceCurrent;
}

Async::RequestId ContractFakeMediaResolver::checkLease(const MediaLease &lease, CheckDone done)
{
    const Async::RequestId id = ++m_nextRequestId;
    leaseCheckRequests.push_back({id, lease, std::move(done), false});
    if (!holdLeaseChecks) {
        completeLeaseCheck(id, true, lease.expiresAtMs);
    }
    return id;
}

void ContractFakeMediaResolver::releaseLease(const MediaLease &lease)
{
    activeLeases.remove(QString::fromStdString(lease.leaseId));
    releasedLeases.push_back(lease);
}

std::optional<std::uint64_t> ContractFakeMediaResolver::beginRead(const PlayableSource &, bool)
{
    const std::uint64_t token = ++m_nextReservation;
    activeReadReservations.insert(token);
    return token;
}

void ContractFakeMediaResolver::endRead(const std::string &, std::uint64_t reservation)
{
    activeReadReservations.remove(reservation);
}

void ContractFakeMediaResolver::setLeaseInvalidatedCallback(LeaseInvalidated callback)
{
    m_leaseInvalidated = std::move(callback);
}

std::optional<ServiceRouteResult> ContractFakeMediaResolver::trackRoute(
    const Track &track, ServiceRoutingTable::TrackUse) const
{
    if (const auto it = m_routesByPath.constFind(QString::fromStdString(track.path)); it != m_routesByPath.cend()) {
        return it.value();
    }
    if (const auto ref = MediaRef::fromUri(track.path)) {
        ServiceRouteResult routed;
        routed.status = ServiceRouteResult::Status::Routed;
        routed.uri = track.path;
        routed.extensionId = ref->extensionId;
        routed.connectionId = track.extensionConnectionId.empty()
            ? std::string("conn-1") : track.extensionConnectionId;
        return routed;
    }
    return std::nullopt;
}

std::string ContractFakeMediaResolver::playbackWaitReason(const Track &track, const ServiceRouteResult &) const
{
    return m_waitReasonsByPath.value(QString::fromStdString(track.path)).toStdString();
}

PlayableSource ContractFakeMediaResolver::makeSourceFor(const Track &track, qint64 expiresAtMs,
                                                        const QString &extensionId,
                                                        const QString &connectionId)
{
    const std::uint64_t leaseNum = ++m_nextLeaseNumber;
    std::string ext = extensionId.toStdString();
    if (const auto ref = MediaRef::fromUri(track.path)) {
        ext = ref->extensionId;
    }
    const std::string connStd = connectionId.toStdString();
    PlayableSource src;
    src.url = "https://example.invalid/stream/" + std::to_string(leaseNum);
    src.expiresAtMs = expiresAtMs;
    src.local = false;
    src.extensionId = ext;
    src.connectionId = connStd;
    src.connectionGeneration = 1;
    src.processGeneration = 1;
    src.mediaPath = track.path;
    src.queueOccurrenceId = track.queueOccurrenceId;
    src.lease = MediaLease{
        ext,
        "lease-" + std::to_string(leaseNum),
        track.queueOccurrenceId,
        connStd,
        1,
        1,
        expiresAtMs,
        false,
    };
    return src;
}

bool ContractFakeMediaResolver::completeResolve(Async::RequestId id,
                                                std::optional<PlayableSource> source,
                                                qint64 expiresAtMs)
{
    for (auto &req : resolveRequests) {
        if (req.id != id || req.completed) continue;
        req.completed = true;
        PlayableSource resolved = source ? std::move(*source) : makeSourceFor(req.track, expiresAtMs);
        resolved.requestedRendition = req.policy.requested;
        if (resolved.lease.valid()) {
            activeLeases.insert(QString::fromStdString(resolved.lease.leaseId), resolved.lease);
        }
        Async::Result<PlayableSource> res;
        res.request = id;
        res.status = Async::Status::Ok;
        res.value = std::move(resolved);
        auto done = std::move(req.done);
        if (done) done(std::move(res));
        return true;
    }
    return false;
}

bool ContractFakeMediaResolver::failResolve(Async::RequestId id, const Async::Error &error)
{
    for (auto &req : resolveRequests) {
        if (req.id != id || req.completed) continue;
        req.completed = true;
        Async::Result<PlayableSource> res;
        res.request = id;
        res.status = Async::Status::Failed;
        res.error = error;
        auto done = std::move(req.done);
        if (done) done(std::move(res));
        return true;
    }
    return false;
}

bool ContractFakeMediaResolver::completeAdmission(int index, bool ok, const QString &error)
{
    if (index < 0 || index >= admissionRequests.size() || admissionRequests[index].completed) {
        return false;
    }
    admissionRequests[index].completed = true;
    auto done = std::move(admissionRequests[index].done);
    if (done) done(ok, error.toStdString());
    return true;
}

bool ContractFakeMediaResolver::completeLeaseCheck(Async::RequestId id, bool ok, qint64 expiresAtMs)
{
    for (auto &req : leaseCheckRequests) {
        if (req.id != id || req.completed) continue;
        req.completed = true;
        Async::Result<LeaseCheckResult> res;
        res.request = id;
        res.status = ok ? Async::Status::Ok : Async::Status::Failed;
        if (ok) {
            res.value = LeaseCheckResult{expiresAtMs};
        } else {
            res.error = {"lease_expired", "Lease expired"};
        }
        auto done = std::move(req.done);
        if (done) done(std::move(res));
        return true;
    }
    return false;
}

void ContractFakeMediaResolver::fireLeaseInvalidated(const QString &extensionId, const QString &connectionId,
                                                     const QString &leaseId, const QString &reason)
{
    if (m_leaseInvalidated) {
        m_leaseInvalidated(extensionId.toStdString(), connectionId.toStdString(),
                           leaseId.toStdString(), reason.toStdString());
    }
}

void ContractFakeMediaResolver::setRouteResult(const QString &path, ServiceRouteResult route)
{
    m_routesByPath.insert(path, std::move(route));
}

void ContractFakeMediaResolver::clearRouteResult(const QString &path)
{
    m_routesByPath.remove(path);
}

void ContractFakeMediaResolver::setPlaybackWaitReason(const QString &path, const QString &reason)
{
    if (reason.isEmpty()) {
        m_waitReasonsByPath.remove(path);
    } else {
        m_waitReasonsByPath.insert(path, reason);
    }
}

int ContractFakeMediaResolver::resolveCountByPurpose(ResolvePurpose purpose) const
{
    int count = 0;
    for (const auto &req : resolveRequests) {
        if (req.purpose == purpose) ++count;
    }
    return count;
}

} // namespace muzaiten::p4
