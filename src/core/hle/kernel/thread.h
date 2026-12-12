// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// PPSSPP Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>
#include <boost/container/flat_set.hpp>
#include <boost/serialization/export.hpp>
#include <queue>
#include "common/common_types.h"
#include "common/mutex.h"
#include "common/thread_queue_list.h"
#include "core/arm/arm_interface.h"
#include "core/core_timing.h"
#include "core/hle/kernel/object.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/resource_limit.h"
#include "core/hle/kernel/wait_object.h"
#include "core/hle/result.h"

namespace Kernel {

class AddressArbiter;
class Mutex;

enum ThreadPriority : u32 {
    ThreadPrioHighest = 0,      ///< Highest thread priority
    ThreadPrioUserlandMax = 24, ///< Highest thread priority for userland apps
    ThreadPrioDefault = 48,     ///< Default thread priority for userland apps
    ThreadPrioLowest = 63,      ///< Lowest thread priority
};

enum ThreadProcessorId : s32 {
    ThreadProcessorIdDefault = -2, ///< Run thread on default core specified by exheader
    ThreadProcessorIdAll = -1,     ///< Run thread on either core
    ThreadProcessorId0 = 0,        ///< Run thread on core 0 (AppCore)
    ThreadProcessorId1 = 1,        ///< Run thread on core 1 (SysCore)
    ThreadProcessorId2 = 2,        ///< Run thread on core 2 (additional n3ds core)
    ThreadProcessorId3 = 3,        ///< Run thread on core 3 (additional n3ds core)
    ThreadProcessorIdMax = 4,      ///< Processor ID must be less than this
};

enum class ThreadStatus {
    Running,      ///< Currently running
    Ready,        ///< Ready to run
    WaitArb,      ///< Waiting on an address arbiter
    WaitSleep,    ///< Waiting due to a SleepThread SVC or time limited
    WaitIPC,      ///< Waiting for the reply from an IPC request
    WaitSynchAny, ///< Waiting due to WaitSynch1 or WaitSynchN with wait_all = false
    WaitSynchAll, ///< Waiting due to WaitSynchronizationN with wait_all = true
    WaitHleEvent, ///< Waiting due to an HLE handler pausing the thread
    Dormant,      ///< Created but not yet made ready
    Dead          ///< Run to completion, or forcefully terminated
};

enum class ThreadWakeupReason {
    Signal, // The thread was woken up by WakeupAllWaitingThreads due to an object signal.
    Timeout // The thread was woken up due to a wait timeout.
};

class Thread;

class WakeupCallback {
public:
    virtual ~WakeupCallback() = default;
    virtual void WakeUp(ThreadWakeupReason reason, std::shared_ptr<Thread> thread,
                        std::shared_ptr<WaitObject> object) = 0;

    virtual bool SupportsSerialization() {
        return true;
    }

private:
    template <class Archive>
    void serialize(Archive& ar, const unsigned int);
    friend class boost::serialization::access;
};

class CpuLimiter {
public:
    CpuLimiter() = default;
    virtual ~CpuLimiter() = 0;

    virtual void Start() = 0;
    virtual void End() = 0;

    virtual void UpdateAppCpuLimit() = 0;

    virtual bool DoTimeLimit(Thread* thread) = 0;

    /// Core 1 has no thread to run.
    virtual void CoreIdle() = 0;

    /// The limiter's state for the diagnostics' thread dump.
    [[nodiscard]] virtual std::string DebugState() const = 0;
};

class CpuLimiterMulti : public CpuLimiter {
public:
    CpuLimiterMulti(Kernel::KernelSystem& kernel);
    ~CpuLimiterMulti() override = default;

    void Initialize(bool is_single);

    void Start() override;
    void End() override;

    void UpdateAppCpuLimit() override;

    bool DoTimeLimit(Thread* thread) override;

    /// With no thread asleep for the limit, the next state change needs no event: nothing runs
    /// to be stopped, nothing sleeps to be woken.
    void CoreIdle() override;

    [[nodiscard]] std::string DebugState() const override;

private:
    enum class SchedState : u32 {
        APP,
        SYS,
    };

    void OnTick(s64 cycles_late);

    /// The SYS part of each period, in core 1's ticks (the period starts with it).
    [[nodiscard]] u64 SysTicks() const;
    /// The state at core 1's time now; the ticks to its next change go to `to_change`.
    SchedState StateNow(u64& to_change) const;
    /// The tick event at the state's next change, if not queued: a thread the limit applies to
    /// runs or sleeps on core 1. With none there the state needs no event; it follows the clock.
    void ArmTick(u64 to_change);

    void WakeupSleepingThreads();

    static constexpr u64 base_tick_interval = nsToCycles(2'000'000); // 2ms

    Kernel::KernelSystem& kernel;
    Core::TimingEventType* tick_event{};

    bool ready = false;
    bool active = false;
    Core1CpuTime app_cpu_time = Core1CpuTime::PREEMPTION_DISABLED;
    /// The state at the last look (StateNow), for the savestate and the thread dump.
    SchedState curr_state{};
    std::queue<u32> sleeping_thread_ids;
    /// Core 1's ticks where a period starts (a SYS part, then an APP part), and whether the tick
    /// event is queued. Not in savestates: a load takes them from the state and the timer.
    u64 origin{};
    bool armed = false;

    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive& ar, const unsigned int);
};

// TODO(PabloMK7): Replace with proper implementation
using CpuLimiterSingle = CpuLimiterMulti;

class ThreadManager {
public:
    explicit ThreadManager(Kernel::KernelSystem& kernel, u32 core_id);
    ~ThreadManager();

    /**
     * Gets the current thread
     */
    Thread* GetCurrentThread() const;

    /**
     * Reschedules to the next available thread (call after current thread is suspended)
     */
    void Reschedule();

    /**
     * The Vita native core's thread switch in the guest's world (an upcall's reschedule):
     * Reschedule's choice and SwitchContext's bookkeeping, without the register file, which the
     * module swaps (AZAHAR_SWITCH_SVC) after the caller saved the running thread's into its
     * Thread::context. Returns the thread to run: the running one when none better is ready, or
     * nullptr when no thread is ready (an idle the module cannot do: the caller exits) or the
     * next is another process's (the queue as it was).
     */
    Thread* SwitchForNative();

    /**
     * Prints the thread queue for debugging purposes
     */
    void DebugThreadQueue();

    /**
     * Returns whether there are any threads that are ready to run.
     */
    bool HaveReadyThreads();

    /**
     * Waits the current thread on a sleep
     */
    void WaitCurrentThread_Sleep();

    /**
     * Stops the current thread and removes it from the thread_list
     */
    void ExitCurrentThread();

    /**
     * Terminates all threads belonging to a specific process.
     */
    void TerminateProcessThreads(std::shared_ptr<Process> process);

    /**
     * Get a const reference to the thread list for debug use
     */
    std::span<const std::shared_ptr<Thread>> GetThreadList() const;

    /// A thread made for this core (KernelSystem::CreateThread) into its lists, by this core's
    /// emulation thread (HostMessage::NewThread from another).
    void AdoptThread(std::shared_ptr<Thread> thread);

    std::shared_ptr<Thread> GetThreadByID(u32 thread_id) const;

    void SetCPU(Core::ARM_Interface& cpu_) {
        cpu = &cpu_;
    }

    void SetScheduleMode(Core1ScheduleMode mode);

    void UpdateAppCpuLimit();

    CpuLimiter* GetCpuLimiter() {
        return (current_schedule_mode == Core1ScheduleMode::Single) ? &single_time_limiter
                                                                    : &multi_time_limiter;
    }

    [[nodiscard]] const Core::TimingEventType* WakeupEventType() const {
        return ThreadWakeupEventType;
    }

private:
    /**
     * Switches the CPU's active thread context to that of the specified thread
     * @param new_thread The thread to switch to
     */
    void SwitchContext(Thread* new_thread);

    /**
     * Pops and returns the next thread from the thread queue
     * @return A pointer to the next ready thread
     */
    Thread* PopNextReadyThread();

    /// Into the ready queue at the thread's priority now, the level it is taken out of again
    /// (Thread::queued_priority): the other emulation thread may change the priority meanwhile.
    void PushReady(Thread* thread, bool front);
    void RemoveReady(Thread* thread);

    /**
     * Callback that will wake up the thread it was scheduled for
     * @param thread_id The ID of the thread that's been awoken
     * @param cycles_late The number of CPU cycles that have passed since the desired wakeup time
     */
    void ThreadWakeupCallback(u64 thread_id, s64 cycles_late);

    Kernel::KernelSystem& kernel;
    u32 core_id;
    Core::ARM_Interface* cpu{};

    std::shared_ptr<Thread> current_thread;
    Common::ThreadQueueList<Thread*, ThreadPrioLowest + 1> ready_queue;
    std::unordered_map<u64, Thread*> wakeup_callback_table;
    /// The table's lock: host 0 looks a thread up in another core's table when it runs the
    /// timeout of a wait it made for that core (System::MoveWaitsToFirstHost) while the core's
    /// own host adds its new threads (AdoptThread).
    Common::Mutex wakeup_table_mutex;

    /// Event type for the thread wake up event
    Core::TimingEventType* ThreadWakeupEventType = nullptr;

    // Lists all threadsthat aren't deleted.
    std::vector<std::shared_ptr<Thread>> thread_list;

    Core1ScheduleMode current_schedule_mode{};
    CpuLimiterSingle single_time_limiter;
    CpuLimiterMulti multi_time_limiter;

    friend class Thread;
    friend class KernelSystem;

    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive& ar, const unsigned int);
};

class Thread final : public WaitObject {
public:
    explicit Thread(KernelSystem&, u32 core_id);
    ~Thread() override;

    std::string GetName() const override {
        return name;
    }
    std::string GetTypeName() const override {
        return "Thread";
    }

    static constexpr HandleType HANDLE_TYPE = HandleType::Thread;
    HandleType GetHandleType() const override {
        return HANDLE_TYPE;
    }

    bool ShouldWait(const Thread* thread) const override;
    void Acquire(Thread* thread) override;

    /**
     * Gets the thread's current priority
     * @return The current thread's priority
     */
    u32 GetPriority() const {
        return current_priority;
    }

    /**
     * Sets the thread's current priority
     * @param priority The new priority
     */
    void SetPriority(u32 priority);

    /**
     * Boost's a thread's priority to the best priority among the thread's held mutexes.
     * This prevents priority inversion via priority inheritance.
     */
    void UpdatePriority();

    /**
     * Temporarily boosts the thread's priority until the next time it is scheduled
     * @param priority The new priority
     */
    void BoostPriority(u32 priority);

    /// A ready thread to the back of its current priority's level. Another emulation thread's
    /// queue is that thread's to change: it moves the thread when it takes the message
    /// (HostMessage::Requeue), as a core takes the 3DS kernel's interrupt for a reschedule.
    void Requeue();

    /**
     * Gets the thread's thread ID
     * @return The thread's ID
     */
    u32 GetThreadId() const {
        return thread_id;
    }

    /**
     * Resumes a thread from waiting
     */
    void ResumeFromWait();

    /// ResumeFromWait's end on the emulation thread that runs this thread's core, for a wake the
    /// other one made (HostMessage::Handoff).
    void ResumeHandedOff();

    /**
     * Schedules an event to wake up the specified thread after the specified delay
     * @param nanoseconds The time this thread will be allowed to sleep for
     * @param thread_safe_mode Set to true if called from a different thread than the emulator
     * thread, such as coroutines.
     */
    void WakeAfterDelay(s64 nanoseconds, bool thread_safe_mode = false);

    /// Unschedules this thread's wakeup event, if one is queued. A scan of every core's event queue
    /// otherwise: each switch to a thread cancels its wakeup, and a thread its own wakeup woke has
    /// none left.
    void CancelWakeup();

    /**
     * Sets the result after the thread awakens (from either WaitSynchronization SVC)
     * @param result Value to set to the returned result
     */
    void SetWaitSynchronizationResult(Result result);

    /**
     * Sets the output parameter value after the thread awakens (from WaitSynchronizationN SVC only)
     * @param output Value to set to the output parameter
     */
    void SetWaitSynchronizationOutput(s32 output);

    /**
     * Retrieves the index that this particular object occupies in the list of objects
     * that the thread passed to WaitSynchronizationN, starting the search from the last element.
     * It is used to set the output value of WaitSynchronizationN when the thread is awakened.
     * When a thread wakes up due to an object signal, the kernel will use the index of the last
     * matching object in the wait objects list in case of having multiple instances of the same
     * object in the list.
     * @param object Object to query the index of.
     */
    s32 GetWaitObjectIndex(const WaitObject* object) const;

    /**
     * Stops a thread, invalidating it from further use
     */
    void Stop();

    /**
     * Returns the Thread Local Storage address of the current thread
     * @returns VAddr of the thread's TLS
     */
    VAddr GetTLSAddress() const {
        return tls_address;
    }

    /**
     * Returns the address of the current thread's command buffer, located in the TLS.
     * @returns VAddr of the thread's command buffer.
     */
    VAddr GetCommandBufferAddress() const;

    /**
     * Returns whether this thread is waiting for all the objects in
     * its wait list to become ready, as a result of a WaitSynchronizationN call
     * with wait_all = true.
     */
    bool IsSleepingOnWaitAll() const {
        return status == ThreadStatus::WaitSynchAll;
    }

    bool CanSchedule() {
        return static_cast<u32>(unschedule_mode) == 0;
    }

    bool SetUnscheduleMode(UnscheduleMode mode);
    bool ClearUnscheduleMode(UnscheduleMode mode);

    Core::ARM_Interface::ThreadContext context{};

    u32 thread_id;

    ThreadStatus status;
    VAddr entry_point;
    VAddr stack_top;

    u32 nominal_priority; ///< Nominal thread priority, as set by the emulated application
    u32 current_priority; ///< Current thread priority, can be temporarily changed
    /// While ready: its level in its core's ready queue, which only that core's emulation thread
    /// changes; current_priority is the other's to set too (Requeue). Not saved: the loaded
    /// queue's.
    u32 queued_priority{};

    u64 last_running_ticks; ///< CPU tick when thread was last running
    /// Whether a wakeup event of this thread's may be queued: set where one is scheduled, cleared
    /// when it fires or is cancelled; true after a savestate load (not saved).
    bool wakeup_queued = false;
    /// The emulation thread whose event lists this thread waits on (Event::AddWaitingThread).
    u8 wait_host = 0;
    /// Woken by the emulation thread that does not run its core, and on its way to the one that
    /// does (HostMessage::Handoff, ResumeHandedOff).
    bool handoff_pending = false;

    s32 processor_id;

    VAddr tls_address; ///< Virtual address of the Thread Local Storage of the thread

    /// Mutexes currently held by this thread, which will be released when it exits.
    boost::container::flat_set<std::shared_ptr<Mutex>> held_mutexes{};

    /// Mutexes that this thread is currently waiting for.
    boost::container::flat_set<std::shared_ptr<Mutex>> pending_mutexes{};

    std::weak_ptr<Process> owner_process{}; ///< Process that owns this thread

    ResourceLimitCategory resource_limit_category{};

    /// Objects that the thread is waiting on, in the same order as they were
    /// passed to WaitSynchronization1/N.
    std::vector<std::shared_ptr<WaitObject>> wait_objects{};

    VAddr wait_address; ///< If waiting on an AddressArbiter, this is the arbitration address
    /// The arbiter it waits at (AddressArbiter::WaitThread), for the second emulation thread's
    /// stop (System::MoveWaitsToFirstHost).
    AddressArbiter* wait_arbiter = nullptr;

    std::string name{};

    /// Callback that will be invoked when the thread is resumed from a waiting state. If the thread
    /// was waiting via WaitSynchronizationN then the object will be the last object that became
    /// available. In case of a timeout, the object will be nullptr.
    std::shared_ptr<WakeupCallback> wakeup_callback{};

    const u32 core_id;

private:
    ThreadManager& thread_manager;

    // Does not represent how real HW works, instead it mimics behaviour
    // taking into account how our scheduler works.
    UnscheduleMode unschedule_mode{};

    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive& ar, const unsigned int);
};

/**
 * Sets up the primary application thread
 * @param kernel The kernel instance on which the thread is created
 * @param entry_point The address at which the thread should start execution
 * @param priority The priority to give the main thread
 * @param owner_process The parent process for the main thread
 * @return A shared pointer to the main thread
 */
std::shared_ptr<Thread> SetupMainThread(KernelSystem& kernel, u32 entry_point, u32 priority,
                                        std::shared_ptr<Process> owner_process);

} // namespace Kernel

BOOST_CLASS_EXPORT_KEY(Kernel::Thread)
BOOST_CLASS_EXPORT_KEY(Kernel::WakeupCallback)

namespace boost::serialization {

template <class Archive>
void save_construct_data(Archive& ar, const Kernel::Thread* t, const unsigned int) {
    ar << t->core_id;
}

template <class Archive>
void load_construct_data(Archive& ar, Kernel::Thread* t, const unsigned int) {
    u32 core_id;
    ar >> core_id;
    ::new (t) Kernel::Thread(Core::Global<Kernel::KernelSystem>(), core_id);
}

} // namespace boost::serialization
