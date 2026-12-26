// SPDX-License-Identifier: MIT
// resource_set.h while another thread registers the set (its ResourceSetCreate held open in the kernel model): an add
// waits for no one and every job names what it added until the owner's last round takes it in; that round is one,
// however many arrive; a free, a remove and a member's left() of what joined; and a promotion, which must wait, waits
// on a lock the owner holds.
#include "kernel_model.h"
#include "../resource_set.h"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace {

using kernel_model::model;

constexpr uint32_t kEngines = TegraGM20BEngine3D | TegraGM20BEngineCopy;
constexpr uint32_t kRead = TegraGM20BSurfaceRead, kWrite = TegraGM20BSurfaceWrite;
constexpr auto kBound = std::chrono::seconds(5);

// Each ResourceSetCreate held at its arrival until released, in order: holds(n) waits for the n-th to arrive
class CreateGate {
public:
    CreateGate()
    {
        std::lock_guard<std::mutex> l(mu_);
        active_ = this;
        kernel_model::arriving.store(&arrive, std::memory_order_release);
    }

    ~CreateGate()
    {
        {
            std::lock_guard<std::mutex> l(mu_);
            released_ = 1u << 30;
            cv_.notify_all();
        }
        kernel_model::arriving.store(nullptr, std::memory_order_release);
        std::lock_guard<std::mutex> l(mu_);
        active_ = nullptr;
    }

    bool holds(uint32_t n)
    {
        std::unique_lock<std::mutex> l(mu_);
        return cv_.wait_for(l, kBound, [&] {
            return arrived_ >= n;
        });
    }

    void releaseOne()
    {
        std::lock_guard<std::mutex> l(mu_);
        released_++;
        cv_.notify_all();
    }

    uint32_t arrived()
    {
        std::lock_guard<std::mutex> l(mu_);
        return arrived_;
    }

private:
    static int arrive(uint32_t method, const void *)
    {
        if (method != TegraGM20BMethodResourceSetCreate)
            return KERN_SUCCESS;
        std::unique_lock<std::mutex> l(mu_);
        CreateGate *g = active_;
        if (!g)
            return KERN_SUCCESS;
        const uint32_t mine = ++g->arrived_;
        g->cv_.notify_all();
        g->cv_.wait(l, [&] {
            return g->released_ >= mine;
        });
        return KERN_SUCCESS;
    }

    uint32_t arrived_ = 0, released_ = 0;
    std::condition_variable cv_;
    static inline std::mutex mu_;
    static inline CreateGate *active_ = nullptr;
};

// Done once `body` has run on its own thread
class Background {
public:
    template <class Body>
    explicit Background(Body body)
        : thread_([this, body] {
              body();
              std::lock_guard<std::mutex> l(mu_);
              done_ = true;
              cv_.notify_all();
          })
    {}

    ~Background()
    {
        thread_.join();
    }

    bool finishes()
    {
        std::unique_lock<std::mutex> l(mu_);
        return cv_.wait_for(l, kBound, [&] {
            return done_;
        });
    }

    bool done()
    {
        std::lock_guard<std::mutex> l(mu_);
        return done_;
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool done_ = false;
    std::thread thread_;
};

class ResourceSetJoin : public testing::Test {
protected:
    gm20b::Kernel kernel;
    gm20b::ResourceSet set;
    gm20b::SetView view;
    gm20b::SurfaceList named;  // what the last job named as its uses
    gm20b::Bo root, a, b, c;
    uint32_t channel = 0;
    const volatile uint32_t *fence = nullptr;

    void SetUp() override
    {
        model = {};
        kernel.observeFrees(set);
        std::string err;
        ASSERT_TRUE(kernel.open(err)) << err;
        ASSERT_TRUE(kernel.allocControl(0x1000, root, gm20b::ControlUse::RootTable));
        ASSERT_TRUE(kernel.alloc(0x10000, true, a));
        ASSERT_TRUE(kernel.alloc(0x10000, true, b));
        ASSERT_TRUE(kernel.alloc(0x10000, true, c));
        ASSERT_TRUE(kernel.channel(kEngines, channel, fence));
        ASSERT_TRUE(set.add(kernel, root, kRead, true));
    }

    // A job that recorded uses of `recorded` (handle, access)
    bool job(const std::vector<std::pair<uint64_t, uint32_t>> &recorded = {})
    {
        gm20b::KernelJob j;
        j.channel = channel;
        uint32_t seqno = 0;
        named = {};
        for (const auto &[handle, access] : recorded)
            named.addAccess(handle, access);
        return gm20b::submitInSet(kernel, set, view, true, j, seqno, nullptr, &named);
    }

    bool jobUses(uint64_t handle, uint32_t access) const
    {
        for (const auto &use : named.uses())
            if (use.handle == handle && (use.access & access))
                return true;
        return false;
    }

    bool member(uint64_t handle)
    {
        set.view(view);
        return view.named(handle);
    }

    bool everyJobsUse(uint64_t handle)
    {
        set.view(view);
        for (const gm20b::SetMember &m : view.outside)
            if (m.handle == handle)
                return true;
        return false;
    }
};

// What the kernel requires of a job submitted while another thread's registration is in the kernel: a BO added then is
// in no set the job names, so the job names it as a use: one jobs write without recording a use (`always`) every job,
// another the jobs that recorded it. The owner's last round then takes them in.
TEST_F(ResourceSetJoin, AnAddDuringAnothersRegistrationWaitsForNoOneAndItsJobsNameIt)
{
    CreateGate gate;
    Background owner([&] {
        set.add(kernel, a, kRead);
    });
    ASSERT_TRUE(gate.holds(1));
    Background joiner([&] {
        EXPECT_TRUE(set.add(kernel, b, kWrite, true));
        EXPECT_TRUE(set.add(kernel, c, kRead));
    });
    ASSERT_TRUE(joiner.finishes()) << "an add waited for another thread's registration";
    EXPECT_FALSE(member(b.handle));
    EXPECT_FALSE(member(c.handle));
    EXPECT_TRUE(everyJobsUse(b.handle));
    EXPECT_FALSE(everyJobsUse(c.handle)) << "a BO no job writes unrecorded is every job's use";
    EXPECT_TRUE(view.joining) << "jobs do not name the set while what joined is outside it";
    ASSERT_TRUE(job());
    EXPECT_TRUE(jobUses(b.handle, kWrite)) << "a job submitted during the registration does not name what joined it";
    EXPECT_FALSE(jobUses(c.handle, kRead | kWrite));
    ASSERT_TRUE(job({{c.handle, kRead}}));
    EXPECT_TRUE(jobUses(c.handle, kRead));
    gate.releaseOne();
    ASSERT_TRUE(gate.holds(2)) << "the owner took no last round for what joined";
    gate.releaseOne();
    ASSERT_TRUE(owner.finishes());
    EXPECT_TRUE(member(a.handle));
    EXPECT_TRUE(member(b.handle)) << "the owner's last round did not take in what joined";
    EXPECT_TRUE(member(c.handle));
    EXPECT_FALSE(everyJobsUse(b.handle));
    EXPECT_FALSE(view.joining);
    ASSERT_TRUE(job({{c.handle, kRead}}));
    EXPECT_FALSE(jobUses(b.handle, kWrite | kRead));
    EXPECT_FALSE(jobUses(c.handle, kWrite | kRead));
}

// What joins during the owner's last round waits for the next registration, as every job's use: the owner makes two
TEST_F(ResourceSetJoin, AStreamOfArrivalsCannotHoldTheOwner)
{
    CreateGate gate;
    Background owner([&] {
        set.add(kernel, a, kRead);
    });
    ASSERT_TRUE(gate.holds(1));
    {
        Background joiner([&] {
            set.add(kernel, b, kRead);
        });
        ASSERT_TRUE(joiner.finishes());
    }
    gate.releaseOne();
    ASSERT_TRUE(gate.holds(2));
    {
        Background joiner([&] {
            set.add(kernel, c, kRead, true);
        });
        ASSERT_TRUE(joiner.finishes());
    }
    gate.releaseOne();
    ASSERT_TRUE(owner.finishes()) << "the owner was held by a stream of arrivals";
    EXPECT_EQ(gate.arrived(), 2u);
    EXPECT_TRUE(member(b.handle));
    EXPECT_FALSE(member(c.handle));
    EXPECT_TRUE(everyJobsUse(c.handle)) << "what joined the last round is named by no job";
    ASSERT_TRUE(job());
    EXPECT_TRUE(jobUses(c.handle, kRead));
}

TEST_F(ResourceSetJoin, AFreedBoThatJoinedLeavesEveryViewAndNoRound)
{
    CreateGate gate;
    Background owner([&] {
        set.add(kernel, a, kRead);
    });
    ASSERT_TRUE(gate.holds(1));
    {
        Background joiner([&] {
            set.add(kernel, b, kRead);
        });
        ASSERT_TRUE(joiner.finishes());
    }
    const uint64_t freed = b.handle;
    set.leaving(freed);
    model.freeBo(freed);
    EXPECT_FALSE(everyJobsUse(freed)) << "a freed BO is still named by every job";
    ASSERT_TRUE(job());
    EXPECT_FALSE(jobUses(freed, kRead | kWrite));
    gate.releaseOne();
    gate.releaseOne();
    ASSERT_TRUE(owner.finishes());
    EXPECT_FALSE(member(freed));
    EXPECT_FALSE(everyJobsUse(freed));
}

// remove() parks: it must see the kernel's set without the BO, so it waits for the owner, on its lock
TEST_F(ResourceSetJoin, ARemoveOfWhatJoinedWaitsForTheOwnerAndTakesItOut)
{
    CreateGate gate;
    Background owner([&] {
        set.add(kernel, a, kRead);
    });
    ASSERT_TRUE(gate.holds(1));
    {
        Background joiner([&] {
            set.add(kernel, b, kRead);
        });
        ASSERT_TRUE(joiner.finishes());
    }
    Background remover([&] {
        set.remove(kernel, {b.handle});
    });
    EXPECT_FALSE(remover.done());
    gate.releaseOne();
    ASSERT_TRUE(gate.holds(2));
    gate.releaseOne();
    ASSERT_TRUE(owner.finishes());
    ASSERT_TRUE(gate.holds(3)) << "the remove made no registration once the owner returned";
    gate.releaseOne();
    ASSERT_TRUE(remover.finishes());
    EXPECT_FALSE(member(b.handle));
    EXPECT_FALSE(everyJobsUse(b.handle));
}

// A member's free while another thread registers: left() waits for no one; the owner makes the set without it
TEST_F(ResourceSetJoin, AMembersFreeDuringAnothersRegistrationIsTakenOutByTheOwner)
{
    ASSERT_TRUE(set.add(kernel, c, kRead));
    CreateGate gate;
    Background owner([&] {
        set.add(kernel, a, kRead);
    });
    ASSERT_TRUE(gate.holds(1));
    const uint64_t freed = c.handle;
    {
        Background freeing([&] {
            kernel.free(c);
        });
        ASSERT_TRUE(freeing.finishes()) << "a member's free waited for another thread's registration";
    }
    EXPECT_FALSE(member(freed));
    gate.releaseOne();
    ASSERT_TRUE(gate.holds(2)) << "no registration made the set without the freed member";
    gate.releaseOne();
    ASSERT_TRUE(owner.finishes());
    EXPECT_EQ(gate.arrived(), 2u);
    EXPECT_FALSE(member(freed));
    EXPECT_TRUE(member(a.handle));
    ASSERT_TRUE(job());
}

// A promotion cannot be a use (the kernel refuses a use of a set member), so it waits for the owner: on a lock it can
// lend its priority to, and done as soon as the owner returns
TEST_F(ResourceSetJoin, APromotionBehindAHeldRegistrationEndsWhenTheOwnerReturns)
{
    ASSERT_TRUE(set.add(kernel, c, kRead));
    CreateGate gate;
    Background owner([&] {
        set.add(kernel, a, kRead);
    });
    ASSERT_TRUE(gate.holds(1));
    Background promoter([&] {
        set.promote(kernel, c.handle);
    });
    EXPECT_FALSE(promoter.done());
    gate.releaseOne();
    ASSERT_TRUE(owner.finishes());
    ASSERT_TRUE(gate.holds(2)) << "the promotion made no registration";
    gate.releaseOne();
    ASSERT_TRUE(promoter.finishes());
    set.view(view);
    EXPECT_TRUE(view.handleAccess(c.handle) & kWrite);
}

TEST_F(ResourceSetJoin, RacingAddsAtRegistrationEndNeverStrandAJoinedMember)
{
    for (int round = 0; round < 64; ++round) {
        gm20b::Bo x, y;
        ASSERT_TRUE(kernel.alloc(0x10000, true, x));
        ASSERT_TRUE(kernel.alloc(0x10000, true, y));
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        auto run = [&](const gm20b::Bo &bo) {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire)) {}
            EXPECT_TRUE(set.add(kernel, bo, kRead));
        };
        Background t1([&] {
            run(x);
        });
        Background t2([&] {
            run(y);
        });
        while (ready.load(std::memory_order_acquire) < 2) {}
        go.store(true, std::memory_order_release);
        ASSERT_TRUE(t1.finishes());
        ASSERT_TRUE(t2.finishes());
        set.view(view);
        EXPECT_FALSE(view.joining) << "round " << round;
        EXPECT_TRUE(view.named(x.handle)) << "round " << round;
        EXPECT_TRUE(view.named(y.handle)) << "round " << round;
        kernel.free(x);
        kernel.free(y);
    }
}

}  // namespace
