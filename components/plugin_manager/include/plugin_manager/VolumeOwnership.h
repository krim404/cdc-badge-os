/**
 * \file VolumeOwnership.h
 * \brief Decides who may access the vfat block device: the badge's own FAT
 *        driver or a USB host over mass storage. One owner at a time.
 *
 * The host takes the volume with its first block access and keeps it until it
 * releases it (eject, disconnect, badge lock, module stop). A host session
 * leaves the badge's cached view of the volume stale: badge block accesses stay
 * refused until the badge driver re-initialises the volume, so cached FAT and
 * directory sectors from before the session are never written back.
 *
 * All transitions and every block access run under one mutex, so no access
 * overlaps a change of owner or a mount or unmount.
 *
 * Header-only and free of ESP-IDF dependencies so host tests run the real code.
 */

#pragma once

#include <atomic>
#include <mutex>

namespace cdc::plugin_manager {

class VolumeOwnership {
public:
    /**
     * \brief Hands the volume to the host and marks the badge's view stale.
     * \return true when this call took the volume from the badge.
     */
    bool hostTake()
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (host_) return false;
        host_ = true;
        stale_ = true;
        return true;
    }

    /**
     * \brief Returns the volume to the badge. The badge's view stays stale
     *        until badgeInit().
     * \return true when the host held the volume.
     */
    bool hostRelease()
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (!host_) return false;
        host_ = false;
        return true;
    }

    /** \brief True while the host holds the volume. */
    bool hostActive() const { return host_; }

    /**
     * \brief Runs a host block access while the host holds the volume.
     * \return false when the host does not hold it, otherwise the result of \p io.
     */
    template <typename Io>
    bool hostAccess(Io&& io)
    {
        std::lock_guard<std::mutex> guard(lock_);
        return host_ && io();
    }

    /** \brief True while the badge driver must not trust its cached view. */
    bool badgeStale() const { return stale_; }

    /**
     * \brief The badge driver re-initialises the volume and drops its cache.
     * \return false while the host holds the volume.
     */
    bool badgeInit()
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (host_) return false;
        stale_ = false;
        return true;
    }

    /**
     * \brief Runs a badge block access while the badge owns a fresh view.
     * \return false when the view is stale, otherwise the result of \p io.
     */
    template <typename Io>
    bool badgeAccess(Io&& io)
    {
        std::lock_guard<std::mutex> guard(lock_);
        return !stale_ && io();
    }

    /**
     * \brief Runs \p fn with no block access in flight (mount, unmount, geometry).
     * \return The result of \p fn.
     */
    template <typename Fn>
    auto exclusive(Fn&& fn)
    {
        std::lock_guard<std::mutex> guard(lock_);
        return fn();
    }

private:
    std::mutex lock_;
    std::atomic<bool> host_{false};
    std::atomic<bool> stale_{false};
};

}  // namespace cdc::plugin_manager
