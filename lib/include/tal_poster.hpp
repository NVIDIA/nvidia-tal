// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.

#pragma once

#include <sys/eventfd.h>
#include <unistd.h>

#include <phosphor-logging/lg2.hpp>
#include <sdeventplus/event.hpp>
#include <sdeventplus/source/io.hpp>

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace tal
{

/**
 * Thread-safe hop onto a daemon's sd_event loop: any thread queues a job and
 * signals an eventfd; an IO source on the loop drains the queue and runs each
 * job in its own try/catch. Used by daemons to give the NST module a way to
 * run their setters on their own loop (registerKnob's LoopPost), since the
 * library's actuation thread must not touch daemon state directly.
 */
class LoopPoster
{
  public:
    explicit LoopPoster(const sdeventplus::Event& event) :
        fd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC))
    {
        if (fd_ < 0)
        {
            throw std::runtime_error("eventfd failed");
        }
        io_ = std::make_unique<sdeventplus::source::IO>(
            event, fd_, EPOLLIN,
            [this](sdeventplus::source::IO&, int, uint32_t) { drain(); });
    }
    ~LoopPoster()
    {
        io_.reset();
        if (fd_ >= 0)
        {
            ::close(fd_);
        }
    }
    LoopPoster(const LoopPoster&) = delete;
    LoopPoster& operator=(const LoopPoster&) = delete;

    /** Any thread. Throws std::runtime_error if the loop cannot be woken. */
    void post(std::function<void()> job)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(std::move(job));
        }
        const uint64_t one = 1;
        const ssize_t n = ::write(fd_, &one, sizeof(one));
        if (n != static_cast<ssize_t>(sizeof(one)) && errno != EAGAIN)
        {
            throw std::runtime_error("eventfd write failed");
        }
    }

    /** The poster as the std::function the NST module takes. */
    std::function<void(std::function<void()>)> asPost()
    {
        return [this](std::function<void()> job) { post(std::move(job)); };
    }

  private:
    void drain() noexcept
    {
        uint64_t count = 0;
        while (::read(fd_, &count, sizeof(count)) < 0 && errno == EINTR)
        {}
        std::deque<std::function<void()>> jobs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            jobs.swap(queue_);
        }
        for (auto& job : jobs)
        {
            try
            {
                job();
            }
            catch (const std::exception& e)
            {
                lg2::error("tal: posted job threw: {ERR}", "ERR", e.what());
            }
            catch (...)
            {
                lg2::error("tal: posted job threw");
            }
        }
    }

    int fd_ = -1;
    std::unique_ptr<sdeventplus::source::IO> io_;
    std::mutex mutex_;
    std::deque<std::function<void()>> queue_;
};

} // namespace tal
