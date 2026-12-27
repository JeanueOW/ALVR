#include "PoseHistory.h"
#include "Logger.h"
#include "Utils.h"
#include "include/openvr_math.h"
#include <limits>
#include <mutex>
#include <optional>

void PoseHistory::OnPoseUpdated(uint64_t targetTimestampNs, FfiDeviceMotion motion) {
    // Put pose history buffer
    TrackingHistoryFrame history;
    history.targetTimestampNs = targetTimestampNs;
    history.motion = motion;

    HmdMatrix_QuatToMat(
        motion.pose.orientation.w,
        motion.pose.orientation.x,
        motion.pose.orientation.y,
        motion.pose.orientation.z,
        &history.rotationMatrix
    );

    std::unique_lock<std::mutex> lock(m_mutex);
    if (!m_transformIdentity)
        history.rotationMatrix = vrmath::matMul33(m_transform, history.rotationMatrix);
    for (int i = 0; i < 3; ++i) {
        const auto& row = m_transform.m[i];
        const auto& p = motion.pose.position;
        history.rotationMatrix.m[i][3] = row[0] * p[0] + row[1] * p[1] + row[2] * p[2] + row[3];
    }

    if (m_poseBuffer.size() == 0) {
        m_poseBuffer.push_back(history);
    } else {
        if (m_poseBuffer.back().targetTimestampNs != targetTimestampNs) {
            // New track info
            m_poseBuffer.push_back(history);
        }
    }
    // The value should match with the client's MAXIMUM_TRACKING_FRAMES in ovr_context.cpp
    if (m_poseBuffer.size() > 120 * 3) {
        m_poseBuffer.pop_front();
    }
}

std::optional<PoseHistory::TrackingHistoryFrame>
PoseHistory::GetBestPoseMatch(const vr::HmdMatrix34_t& pose) const {
    std::unique_lock<std::mutex> lock(m_mutex);
    // Identical rotations are common during translation or when tracking is still.
    // Keep rotation as the primary match across tracking origins, break ties by
    // position, and prefer the newest sample when the complete pose is identical.
    float bestRotation = std::numeric_limits<float>::infinity();
    float bestPosition = std::numeric_limits<float>::infinity();
    auto best = m_poseBuffer.rend();
    for (auto it = m_poseBuffer.rbegin(); it != m_poseBuffer.rend(); ++it) {
        float rotation = 0, position = 0;
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) {
                const float diff = it->rotationMatrix.m[i][j] - pose.m[i][j];
                rotation += diff * diff;
            }
            const float diff = it->rotationMatrix.m[i][3] - pose.m[i][3];
            position += diff * diff;
        }
        if (rotation < bestRotation || (rotation == bestRotation && position < bestPosition)) {
            best = it;
            bestRotation = rotation;
            bestPosition = position;
            if (rotation == 0 && position == 0)
                break;
        }
    }
    if (best != m_poseBuffer.rend())
        return *best;

    Debug("PoseHistory::GetBestPoseMatch: No pose matched.");
    return {};
}

std::optional<PoseHistory::TrackingHistoryFrame>
PoseHistory::GetPoseAt(uint64_t timestampNs) const {
    std::unique_lock<std::mutex> lock(m_mutex);
    for (auto it = m_poseBuffer.rbegin(), end = m_poseBuffer.rend(); it != end; ++it) {
        if (it->targetTimestampNs == timestampNs)
            return *it;
    }

    Debug("PoseHistory::GetPoseAt: No pose matched.");
    return {};
}

void PoseHistory::SetTransform(const vr::HmdMatrix34_t& transform) {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_transform = transform;

    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            if (transform.m[i][j] != (i == j ? 1 : 0)) {
                m_transformIdentity = false;
                return;
            }
        }
    }
    m_transformIdentity = true;
}
