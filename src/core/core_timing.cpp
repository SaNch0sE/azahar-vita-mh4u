// Copyright 2008 Dolphin Emulator Project / 2017 Citra Emulator Project
// Licensed under GPLv2+
// Refer to the license.txt file included.

#include <algorithm>
#include <random>
#include <tuple>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <fmt/format.h>
#include "common/process_clock.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "core/core_timing.h"
#include "video_core/renderer_sgxd/sgxd_flags.h"

namespace Core {

#ifdef VITA_DIAGNOSTICS
namespace {
// Keyed by the type's address while it lives, but the name is copied in: a state load
// frees every TimingEventType (Shutdown(true) resets the timing), and the report comes later.
struct EventTally {
    std::string name;
    u64 count, us;
};
std::mutex event_census_lock;
std::unordered_map<const TimingEventType*, EventTally> event_census;
} // namespace

std::string Timing::TakeEventCensus() {
    std::vector<std::pair<const TimingEventType*, EventTally>> all;
    {
        std::scoped_lock lk{event_census_lock};
        all.assign(event_census.begin(), event_census.end());
        event_census.clear();
    }
    std::sort(all.begin(), all.end(),
              [](const auto& x, const auto& y) { return x.second.us > y.second.us; });
    std::string out;
    for (const auto& [type, c] : all) {
        out += fmt::format("{}{} {}x {:.1f} ms", out.empty() ? "" : ", ", c.name, c.count,
                           c.us / 1000.0);
    }
    return out.empty() ? std::string{"none"} : out;
}
#endif

// Sort by time, unless the times are the same, in which case sort by the order added to the queue
bool Timing::Event::operator>(const Timing::Event& right) const {
    return std::tie(time, fifo_order) > std::tie(right.time, right.fifo_order);
}

bool Timing::Event::operator<(const Timing::Event& right) const {
    return std::tie(time, fifo_order) < std::tie(right.time, right.fifo_order);
}

Timing::Timing(std::size_t num_cores, u32 cpu_clock_percentage, s64 override_base_ticks) {
#ifdef VITA_DIAGNOSTICS
    {
        // The last timing's event types are gone; a new one could reuse an old address.
        std::scoped_lock lk{event_census_lock};
        event_census.clear();
    }
#endif
    // Generate non-zero base tick count to simulate time the system ran before launching the game.
    // This accounts for games that rely on the system tick to seed randomness.
    const auto base_ticks = override_base_ticks >= 0 ? override_base_ticks : GenerateBaseTicks();

    timers.resize(num_cores);
    for (std::size_t i = 0; i < num_cores; ++i) {
        timers[i] = std::make_shared<Timer>(base_ticks);
    }
    UpdateClockSpeed(cpu_clock_percentage);
    current_timer.fill(timers[0].get());
}

s64 Timing::GenerateBaseTicks() {
    if (Settings::values.init_ticks_type.GetValue() == Settings::InitTicks::Fixed) {
        return Settings::values.init_ticks_override.GetValue();
    }
    // Bounded to 32 bits to make sure we don't generate too high of a counter and risk overflowing.
    std::mt19937 random_gen(std::random_device{}());
    return random_gen();
}

void Timing::UpdateClockSpeed(u32 cpu_clock_percentage) {
    clock_percentage = cpu_clock_percentage;
    for (auto& timer : timers) {
        timer->cpu_clock_scale = 100.0 / cpu_clock_percentage;
    }
}

TimingEventType* Timing::RegisterEvent(const std::string& name, TimedCallback callback) {
    // check for existing type with same name.
    // we want event type names to remain unique so that we can use them for serialization.
    auto info = event_types.emplace(name, TimingEventType{});
    TimingEventType* event_type = &info.first->second;
    event_type->name = &info.first->first;
    if (callback != nullptr) {
        event_type->callback = callback;
    }
    return event_type;
}

void Timing::ScheduleEvent(s64 cycles_into_future, const TimingEventType* event_type,
                           std::uintptr_t user_data, std::size_t core_id, bool thread_safe_mode) {
    if (event_queue_locked) {
        return;
    }

    ASSERT(event_type != nullptr);
    Timing::Timer* timer = nullptr;
    Timing::Timer* const current = current_timer[ThisHost()];
    if (core_id == std::numeric_limits<std::size_t>::max()) {
        timer = current;
    } else {
        ASSERT(core_id < timers.size());
        timer = timers.at(core_id).get();
        // Another emulation thread's timer: its tick count is not this thread's to read.
        thread_safe_mode |= HostOfCore(static_cast<u32>(core_id)) != ThisHost();
    }

    if (thread_safe_mode) {
        // The tick count of another thread's timer cannot be read here, so the delay travels with
        // the event and MoveEvents() turns it into an absolute time on the owning thread. That is
        // what lets it be honoured as written, with no floor (MAX_SLICE_LENGTH * 2 cycles,
        // 8.55 ms of emulated time) to keep an absolute time computed from a racily read tick
        // count from landing in the past.
        timer->ts_queue.Push(
            Event{std::max<s64>(0, cycles_into_future), 0, user_data, event_type, true});
    } else {
        s64 timeout = timer->GetTicks() + cycles_into_future;
        if (current == timer) {
            // If this event needs to be scheduled before the next advance(), force one early
            if (!timer->is_timer_sane)
                timer->ForceExceptionCheck(cycles_into_future);

            timer->event_queue.emplace_back(
                Event{timeout, timer->event_fifo_id++, user_data, event_type});
            std::push_heap(timer->event_queue.begin(), timer->event_queue.end(), std::greater<>());
        } else {
            timer->ts_queue.Push(Event{static_cast<s64>(timer->GetTicks() + cycles_into_future), 0,
                                       user_data, event_type});
        }
    }
}

void Timing::UnscheduleEvent(const TimingEventType* event_type, std::uintptr_t user_data) {
    if (event_queue_locked) {
        return;
    }
    // This emulation thread's timers: the other's queues are its own to change.
    const u32 host = ThisHost();
    for (u32 i = 0; i < timers.size(); i++) {
        if (HostOfCore(i) != host) {
            continue;
        }
        const auto& timer = timers[i];
        auto itr = std::remove_if(
            timer->event_queue.begin(), timer->event_queue.end(),
            [&](const Event& e) { return e.type == event_type && e.user_data == user_data; });

        // Removing random items breaks the invariant so we have to re-establish it.
        if (itr != timer->event_queue.end()) {
            timer->event_queue.erase(itr, timer->event_queue.end());
            std::make_heap(timer->event_queue.begin(), timer->event_queue.end(), std::greater<>());
        }
    }
    // TODO:remove events from ts_queue
}

bool Timing::MoveEvent(const TimingEventType* event_type, std::uintptr_t user_data,
                       std::size_t from, std::size_t to) {
    Timer& src = *timers.at(from);
    Timer& dst = *timers.at(to);
    src.MoveEvents();
    const auto it = std::find_if(src.event_queue.begin(), src.event_queue.end(), [&](const Event& e) {
        return e.type == event_type && e.user_data == user_data;
    });
    if (it == src.event_queue.end()) {
        return false;
    }
    Event moved = *it;
    src.event_queue.erase(it);
    std::make_heap(src.event_queue.begin(), src.event_queue.end(), std::greater<>());
    moved.fifo_order = dst.event_fifo_id++;
    dst.event_queue.push_back(moved);
    std::push_heap(dst.event_queue.begin(), dst.event_queue.end(), std::greater<>());
    return true;
}

void Timing::RemoveEvent(const TimingEventType* event_type) {
    if (event_queue_locked) {
        return;
    }
    const u32 host = ThisHost();
    for (u32 i = 0; i < timers.size(); i++) {
        if (HostOfCore(i) != host) {
            continue;
        }
        const auto& timer = timers[i];
        auto itr = std::remove_if(timer->event_queue.begin(), timer->event_queue.end(),
                                  [&](const Event& e) { return e.type == event_type; });

        // Removing random items breaks the invariant so we have to re-establish it.
        if (itr != timer->event_queue.end()) {
            timer->event_queue.erase(itr, timer->event_queue.end());
            std::make_heap(timer->event_queue.begin(), timer->event_queue.end(), std::greater<>());
        }
    }
    // TODO:remove events from ts_queue
}

void Timing::SetCurrentTimer(std::size_t core_id) {
    current_timer[ThisHost()] = timers[core_id].get();
}

s64 Timing::GetTicks() const {
    return current_timer[ThisHost()]->GetTicks();
}

s64 Timing::GetGlobalTicks() const {
    const auto& timer =
        std::max_element(timers.cbegin(), timers.cend(), [](const auto& a, const auto& b) {
            return a->GetTicks() < b->GetTicks();
        });
    return (*timer)->GetTicks();
}

std::chrono::microseconds Timing::GetGlobalTimeUs() const {
    return std::chrono::microseconds{GetGlobalTicks() * 1000000 / BASE_CLOCK_RATE_ARM11};
}

std::shared_ptr<Timing::Timer> Timing::GetTimer(std::size_t cpu_id) {
    return timers[cpu_id];
}

Timing::Timer::Timer(s64 base_ticks) : executed_ticks(base_ticks) {}

Timing::Timer::~Timer() {
    MoveEvents();
}

u64 Timing::Timer::GetTicks() const {
    u64 ticks = static_cast<u64>(executed_ticks);
    if (!is_timer_sane) {
        ticks += slice_length - downcount;
    }
    return ticks;
}

void Timing::Timer::AddTicks(u64 ticks) {
    downcount -= static_cast<u64>(ticks * cpu_clock_scale);
}

void Timing::Timer::AddScaledTicks(u64 ticks) {
    downcount -= static_cast<s64>(ticks);
}

u64 Timing::Timer::GetIdleTicks() const {
    return static_cast<u64>(idled_cycles);
}

void Timing::Timer::ForceExceptionCheck(s64 cycles) {
    cycles = std::max<s64>(0, cycles);
    if (downcount > cycles) {
        slice_length -= downcount - cycles;
        downcount = cycles;
    }
}

void Timing::Timer::MoveEvents() {
    for (Event ev; ts_queue.Pop(ev);) {
        if (ev.relative) {
            // Safe here: this runs on the thread that owns the timer.
            ev.time += static_cast<s64>(GetTicks());
            ev.relative = false;
        }
        ev.fifo_order = event_fifo_id++;
        event_queue.emplace_back(std::move(ev));
        std::push_heap(event_queue.begin(), event_queue.end(), std::greater<>());
    }
}

s64 Timing::Timer::EventTime(const TimingEventType* type, std::uintptr_t user_data) const {
    for (const Event& e : event_queue) {
        if (e.type == type && e.user_data == user_data) {
            return e.time;
        }
    }
    return -1;
}

std::size_t Timing::Timer::EventCount(const TimingEventType* type) const {
    return static_cast<std::size_t>(std::count_if(
        event_queue.begin(), event_queue.end(), [&](const Event& e) { return e.type == type; }));
}

const Timing::Event* Timing::Timer::DeadlineEvent() const {
    if (event_queue.empty()) {
        return nullptr;
    }
    // The heap orders by time alone; with slack the soonest deadline can be any event's. The
    // queue holds a handful of events.
    const Event* best = &event_queue.front();
    s64 best_at = best->time + best->type->slack;
    for (const Event& e : event_queue) {
        const s64 at = e.time + e.type->slack;
        if (at < best_at || (at == best_at && e < *best)) {
            best = &e;
            best_at = at;
        }
    }
    return best;
}

s64 Timing::Timer::GetMaxSliceLength() const {
    if (const Event* next_event = DeadlineEvent()) {
        const s64 at = next_event->time + next_event->type->slack;
        ASSERT(at - executed_ticks > 0);
        return at - executed_ticks;
    }
    return MAX_SLICE_LENGTH;
}

const TimingEventType* Timing::Timer::NextEventType() const {
    const Event* next_event = DeadlineEvent();
    return next_event ? next_event->type : nullptr;
}

void Timing::Timer::Advance() {
    MoveEvents();

    s64 cycles_executed = slice_length - downcount;
    idled_cycles = 0;
    executed_ticks += cycles_executed;
    slice_length = 0;
    downcount = 0;

    is_timer_sane = true;

    while (!event_queue.empty() && event_queue.front().time <= executed_ticks) {
        Event evt = std::move(event_queue.front());
        std::pop_heap(event_queue.begin(), event_queue.end(), std::greater<>());
        event_queue.pop_back();
        if (evt.type->callback != nullptr) {
            // tracelog: which events wake the emulation thread (the names live as long as the
            // event types).
            SgxdRenderer::SgxdTrace(evt.type->name->c_str(),
                                  static_cast<unsigned>(executed_ticks - evt.time));
#ifdef VITA_DIAGNOSTICS
            static const bool census = SgxdRenderer::SgxdFlag("looptimes");
            const s64 t0 = census ? Common::ProcessClock::now().time_since_epoch().count() : 0;
#endif
            evt.type->callback(evt.user_data, static_cast<int>(executed_ticks - evt.time));
#ifdef VITA_DIAGNOSTICS
            if (census) {
                const s64 t1 = Common::ProcessClock::now().time_since_epoch().count();
                std::scoped_lock lk{event_census_lock};
                EventTally& e = event_census[evt.type];
                if (e.count == 0) {
                    e.name = *evt.type->name;
                }
                e.count++;
                e.us += static_cast<u64>(t1 - t0);
            }
#endif
        } else {
            LOG_ERROR(Core, "Event '{}' has no callback", *evt.type->name);
        }
    }

    is_timer_sane = false;
}

void Timing::Timer::SetNextSlice(s64 max_slice_length) {
    slice_length = max_slice_length;

    // Still events left (scheduled in the future)
    if (const Event* next_event = DeadlineEvent()) {
        slice_length = static_cast<int>(std::min<s64>(
            next_event->time + next_event->type->slack - executed_ticks, max_slice_length));
    }

    downcount = slice_length;
}

void Timing::Timer::Idle() {
    idled_cycles += downcount;
    downcount = 0;
}

s64 Timing::Timer::GetDowncount() const {
    return downcount;
}

} // namespace Core
