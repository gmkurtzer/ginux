#![no_std]

pub const MAX_GROUPS: usize = 64;
pub const MAX_SIGNAL: u8 = 64;
pub const CAP_SYS_ADMIN: u64 = 1 << 21;
/// SIGKILL and SIGSTOP: never blockable and never caught or ignored.
const UNBLOCKABLE_SIGNALS: u64 = (1 << (9 - 1)) | (1 << (19 - 1));

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum ProcessError {
    TableFull,
    DescriptorFull,
    PipeFull,
    InvalidTask,
    StaleTask,
    InvalidParent,
    InvalidState,
    NotChild,
    NoExitedChild,
    InvalidSignal,
    SignalBlocked,
    PermissionDenied,
    InvalidCredential,
    GroupLimit,
    CounterOverflow,
    WouldBlock,
    InvalidFutex,
    FutexFull,
    TimerFull,
    InvalidTimer,
    EventLimit,
    InvalidEvent,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum SignalAction {
    Default,
    Ignore,
    Handler(u64),
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum SignalDelivery {
    Default(u8),
    Ignored(u8),
    Handler { signal: u8, address: u64 },
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct TaskId {
    pub pid: u32,
    generation: u32,
}

impl TaskId {
    pub const fn generation(self) -> u32 {
        self.generation
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum TaskState {
    Running,
    Exited(i32),
    /// Terminated by an unhandled signal (number, no core dump tracking).
    Signaled(u8),
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Credentials {
    pub uid: u32,
    pub gid: u32,
    groups: [u32; MAX_GROUPS],
    group_count: u8,
    pub capabilities: u64,
}

impl Credentials {
    pub const fn root() -> Self {
        Self {
            uid: 0,
            gid: 0,
            groups: [0; MAX_GROUPS],
            group_count: 0,
            capabilities: u64::MAX,
        }
    }

    pub const fn unprivileged(uid: u32, gid: u32) -> Self {
        Self {
            uid,
            gid,
            groups: [0; MAX_GROUPS],
            group_count: 0,
            capabilities: 0,
        }
    }

    pub fn groups(&self) -> &[u32] {
        &self.groups[..self.group_count as usize]
    }

    pub fn set_groups(&mut self, groups: &[u32]) -> Result<(), ProcessError> {
        if self.uid != 0 || groups.len() > MAX_GROUPS {
            return Err(if groups.len() > MAX_GROUPS {
                ProcessError::GroupLimit
            } else {
                ProcessError::PermissionDenied
            });
        }
        self.groups.fill(0);
        self.groups[..groups.len()].copy_from_slice(groups);
        self.group_count = groups.len() as u8;
        Ok(())
    }

    pub fn set_uid(&mut self, uid: u32) -> Result<(), ProcessError> {
        if self.uid != 0 && uid != self.uid {
            return Err(ProcessError::PermissionDenied);
        }
        self.uid = uid;
        if uid != 0 {
            self.capabilities = 0;
        }
        Ok(())
    }

    pub fn set_gid(&mut self, gid: u32) -> Result<(), ProcessError> {
        if self.uid != 0 && gid != self.gid {
            return Err(ProcessError::PermissionDenied);
        }
        self.gid = gid;
        Ok(())
    }

    pub fn drop_capabilities(&mut self, keep: u64) {
        self.capabilities &= keep;
    }
}

#[derive(Clone, Copy)]
struct Task {
    occupied: bool,
    id: TaskId,
    tgid: u32,
    parent: u32,
    process_group: u32,
    session: u32,
    state: TaskState,
    credentials: Credentials,
    signal_mask: u64,
    pending_signals: u64,
    exec_epoch: u32,
    signal_actions: [SignalAction; MAX_SIGNAL as usize],
    signal_frame_active: bool,
    saved_signal_mask: u64,
}

impl Task {
    const fn empty() -> Self {
        Self {
            occupied: false,
            id: TaskId {
                pid: 0,
                generation: 0,
            },
            tgid: 0,
            parent: 0,
            process_group: 0,
            session: 0,
            state: TaskState::Exited(0),
            credentials: Credentials::unprivileged(0, 0),
            signal_mask: 0,
            pending_signals: 0,
            exec_epoch: 0,
            signal_actions: [SignalAction::Default; MAX_SIGNAL as usize],
            signal_frame_active: false,
            saved_signal_mask: 0,
        }
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct TaskView {
    pub id: TaskId,
    pub tgid: u32,
    pub parent: u32,
    pub process_group: u32,
    pub session: u32,
    pub state: TaskState,
    pub credentials: Credentials,
    pub exec_epoch: u32,
}

/// `wait4` option bits the managed wait path understands. `WNOHANG`,
/// `WUNTRACED`, and `WCONTINUED` match Linux; the `__W*` thread-selection
/// bits are accepted and have no effect because thread-group members are
/// joined over a futex and never reaped by `wait`. Any other bit is an
/// explicit caller error. Job-control stops are not mediated, so no stopped
/// or continued child is ever produced; accepting `WUNTRACED`/`WCONTINUED`
/// only keeps libc callers that pass them from failing.
pub const WNOHANG: u32 = 1;
pub const WUNTRACED: u32 = 2;
pub const WCONTINUED: u32 = 8;
pub const WAIT_THREAD_FLAGS: u32 = 0x2000_0000 | 0x4000_0000 | 0x8000_0000;
pub const WAIT_ALLOWED_OPTIONS: u32 = WNOHANG | WUNTRACED | WCONTINUED | WAIT_THREAD_FLAGS;

/// Which children a `wait` call selects. Matches `wait4` pid semantics:
/// any child, the caller's process group (`wait4` pid 0, resolved by the
/// caller), one process group, or one specific child pid.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum WaitTarget {
    Any,
    Group(u32),
    Specific(u32),
}

/// How a reaped child terminated: an exit code or a fatal signal number.
/// Encodes to the Linux wait status word with [`ChildStatus::word`].
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum ChildStatus {
    Exited(i32),
    Signaled(u8),
}

impl ChildStatus {
    /// Linux wait status word: exit code in bits 8-15, signal number in
    /// bits 0-6 with no core-dump bit.
    pub const fn word(self) -> u32 {
        match self {
            ChildStatus::Exited(code) => ((code as u32) & 0xff) << 8,
            ChildStatus::Signaled(signal) => (signal as u32) & 0x7f,
        }
    }

    /// Shell-style summary (`128 + signal` for signaled children) for
    /// diagnostics that previously only carried exit codes.
    pub const fn shell_code(self) -> i32 {
        match self {
            ChildStatus::Exited(code) => code,
            ChildStatus::Signaled(signal) => 128 + signal as i32,
        }
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct WaitResult {
    pub child: TaskId,
    pub status: ChildStatus,
}

/// What a fork or clone creates.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum NewTask {
    Process,
    /// A further thread of its creator's process.
    Thread,
}

impl NewTask {
    pub const fn from_clone_flags(flags: u64) -> Self {
        const CLONE_THREAD: u64 = 0x1_0000;
        if flags & CLONE_THREAD == 0 {
            Self::Process
        } else {
            Self::Thread
        }
    }
}

pub struct ProcessTable<const TASKS: usize> {
    tasks: [Task; TASKS],
    next_pid: u32,
    next_generation: u32,
}

impl<const TASKS: usize> Default for ProcessTable<TASKS> {
    fn default() -> Self {
        Self::new()
    }
}

impl<const TASKS: usize> ProcessTable<TASKS> {
    pub const fn new() -> Self {
        Self {
            tasks: [Task::empty(); TASKS],
            next_pid: 1,
            next_generation: 1,
        }
    }

    pub fn create_init(&mut self, credentials: Credentials) -> Result<TaskId, ProcessError> {
        if self.tasks.iter().any(|task| task.occupied) {
            return Err(ProcessError::InvalidState);
        }
        self.allocate(0, 1, 1, 1, credentials)
    }

    fn allocate(
        &mut self,
        parent: u32,
        tgid: u32,
        process_group: u32,
        session: u32,
        credentials: Credentials,
    ) -> Result<TaskId, ProcessError> {
        let slot = self
            .tasks
            .iter()
            .position(|task| !task.occupied)
            .ok_or(ProcessError::TableFull)?;
        let id = TaskId {
            pid: self.next_pid,
            generation: self.next_generation,
        };
        self.next_pid = self
            .next_pid
            .checked_add(1)
            .ok_or(ProcessError::TableFull)?;
        self.next_generation = self
            .next_generation
            .checked_add(1)
            .ok_or(ProcessError::TableFull)?;
        self.tasks[slot] = Task {
            occupied: true,
            id,
            tgid: if tgid == 0 { id.pid } else { tgid },
            parent,
            process_group: if process_group == 0 {
                id.pid
            } else {
                process_group
            },
            session: if session == 0 { id.pid } else { session },
            state: TaskState::Running,
            credentials,
            signal_mask: 0,
            pending_signals: 0,
            exec_epoch: 0,
            signal_actions: [SignalAction::Default; MAX_SIGNAL as usize],
            signal_frame_active: false,
            saved_signal_mask: 0,
        };
        Ok(id)
    }

    fn index(&self, id: TaskId) -> Result<usize, ProcessError> {
        match self
            .tasks
            .iter()
            .position(|task| task.occupied && task.id.pid == id.pid)
        {
            Some(index) if self.tasks[index].id == id => Ok(index),
            Some(_) => Err(ProcessError::StaleTask),
            None => Err(ProcessError::InvalidTask),
        }
    }

    /// Latest view for a virtual pid in any occupied state, or `None` once
    /// reaped. Selector validation uses this; pids are never reused within
    /// a table, so no generation check applies.
    pub fn lookup(&self, pid: u32) -> Option<TaskView> {
        self.tasks
            .iter()
            .find(|task| task.occupied && task.id.pid == pid)
            .map(|task| TaskView {
                id: task.id,
                tgid: task.tgid,
                parent: task.parent,
                process_group: task.process_group,
                session: task.session,
                state: task.state,
                credentials: task.credentials,
                exec_epoch: task.exec_epoch,
            })
    }

    pub fn view(&self, id: TaskId) -> Result<TaskView, ProcessError> {
        let task = self.tasks[self.index(id)?];
        Ok(TaskView {
            id: task.id,
            tgid: task.tgid,
            parent: task.parent,
            process_group: task.process_group,
            session: task.session,
            state: task.state,
            credentials: task.credentials,
            exec_epoch: task.exec_epoch,
        })
    }

    pub fn fork(&mut self, parent: TaskId) -> Result<TaskId, ProcessError> {
        let parent = self.tasks[self.index(parent)?];
        if parent.state != TaskState::Running {
            return Err(ProcessError::InvalidParent);
        }
        let child = self.allocate(
            parent.tgid,
            0,
            parent.process_group,
            parent.session,
            parent.credentials,
        )?;
        // Linux fork copies the signal mask and dispositions (including an
        // active handler frame on the copied stack); the child's pending set
        // starts empty.
        let index = self.index(child)?;
        let task = &mut self.tasks[index];
        task.signal_mask = parent.signal_mask;
        task.signal_actions = parent.signal_actions;
        task.signal_frame_active = parent.signal_frame_active;
        task.saved_signal_mask = parent.saved_signal_mask;
        Ok(child)
    }

    pub fn clone_thread(&mut self, leader: TaskId) -> Result<TaskId, ProcessError> {
        let leader = self.tasks[self.index(leader)?];
        if leader.state != TaskState::Running {
            return Err(ProcessError::InvalidParent);
        }
        self.allocate(
            leader.parent,
            leader.tgid,
            leader.process_group,
            leader.session,
            leader.credentials,
        )
    }

    pub fn exec(&mut self, id: TaskId) -> Result<u32, ProcessError> {
        let index = self.index(id)?;
        let task = &mut self.tasks[index];
        if task.state != TaskState::Running {
            return Err(ProcessError::InvalidState);
        }
        // Linux execve keeps the pending set and the signal mask, resets
        // caught signals to their default action, and keeps ignored ones.
        // The new image has no handler frame to return from.
        task.signal_frame_active = false;
        task.saved_signal_mask = 0;
        for action in &mut task.signal_actions {
            if *action != SignalAction::Ignore {
                *action = SignalAction::Default;
            }
        }
        task.exec_epoch = task
            .exec_epoch
            .checked_add(1)
            .ok_or(ProcessError::InvalidState)?;
        Ok(task.exec_epoch)
    }

    pub fn exit(&mut self, id: TaskId, status: i32) -> Result<(), ProcessError> {
        let index = self.index(id)?;
        if self.tasks[index].state != TaskState::Running {
            return Err(ProcessError::InvalidState);
        }
        self.tasks[index].state = TaskState::Exited(status);
        self.adopt_orphans(self.tasks[index].tgid);
        Ok(())
    }

    /// Retire a dead thread immediately; only process leaders are waitable.
    pub fn reap_thread(&mut self, id: TaskId) -> Result<(), ProcessError> {
        let index = self.index(id)?;
        let task = self.tasks[index];
        if task.id.pid == task.tgid || task.state == TaskState::Running {
            return Err(ProcessError::InvalidState);
        }
        self.tasks[index] = Task::empty();
        Ok(())
    }

    /// Linux exec collapses a thread group into its leader's identity.
    pub fn exec_group(&mut self, caller: TaskId) -> Result<(TaskId, u32), ProcessError> {
        let caller_index = self.index(caller)?;
        let mut replacement = self.tasks[caller_index];
        let leader_index = self
            .tasks
            .iter()
            .position(|task| task.occupied && task.id.pid == replacement.tgid)
            .ok_or(ProcessError::InvalidTask)?;
        let leader = self.tasks[leader_index];
        replacement.id = leader.id;
        replacement.parent = leader.parent;
        replacement.state = TaskState::Running;
        replacement.exec_epoch = leader.exec_epoch;
        for task in &mut self.tasks {
            if task.occupied && task.tgid == leader.id.pid {
                *task = Task::empty();
            }
        }
        self.tasks[leader_index] = replacement;
        let epoch = self.exec(leader.id)?;
        Ok((leader.id, epoch))
    }

    /// Record termination by an unhandled signal. The task must be running;
    /// zombies keep whatever outcome they already reported.
    pub fn signaled(&mut self, id: TaskId, signal: u8) -> Result<(), ProcessError> {
        if signal == 0 || signal > MAX_SIGNAL {
            return Err(ProcessError::InvalidSignal);
        }
        let index = self.index(id)?;
        if self.tasks[index].state != TaskState::Running {
            return Err(ProcessError::InvalidState);
        }
        self.tasks[index].state = TaskState::Signaled(signal);
        self.adopt_orphans(self.tasks[index].tgid);
        Ok(())
    }

    /// Once the last running thread of `tgid` is gone, hand its children,
    /// including ones that already exited, to init so init can reap them.
    /// While any of its threads still runs, the process keeps its children.
    fn adopt_orphans(&mut self, tgid: u32) {
        let group_running = self
            .tasks
            .iter()
            .any(|task| task.occupied && task.tgid == tgid && task.state == TaskState::Running);
        if group_running {
            return;
        }
        for task in &mut self.tasks {
            if task.occupied && task.parent == tgid {
                task.parent = 1;
            }
        }
    }

    fn is_waitable_child(&self, task: &Task, parent_pid: u32, target: WaitTarget) -> bool {
        // Thread-group members are joined over a futex, never reaped: only
        // leaders (tgid == pid) are waitable children.
        task.occupied
            && task.parent == parent_pid
            && task.id.pid == task.tgid
            && match target {
                WaitTarget::Any => true,
                WaitTarget::Group(group) => task.process_group == group,
                WaitTarget::Specific(pid) => task.id.pid == pid,
            }
    }

    /// Whether the caller has any unwaited-for child matching the target,
    /// running or already reportable. The supervision loop maps "none" to
    /// `ECHILD` even for blocking waits, matching the kernel.
    pub fn has_waitable_child(
        &self,
        parent: TaskId,
        target: WaitTarget,
    ) -> Result<bool, ProcessError> {
        let parent_index = self.index(parent)?;
        if self.tasks[parent_index].state != TaskState::Running {
            return Err(ProcessError::InvalidState);
        }
        let parent_pid = self.tasks[parent_index].tgid;
        Ok(self
            .tasks
            .iter()
            .any(|task| self.is_waitable_child(task, parent_pid, target)))
    }

    /// Reap one reportable child: exited or signaled. Threads are never
    /// reportable (`NotChild` for a specific thread pid). A specific pid
    /// that names no child is `NotChild`; anything else with nothing
    /// reportable yet is `NoExitedChild`, which the supervisor turns into a
    /// parked blocking wait or a zero `WNOHANG` return. `options` is
    /// accepted for interface symmetry and currently only selects which
    /// outcomes exist; no stopped or continued state is produced because
    /// job-control stops are not mediated.
    pub fn wait(
        &mut self,
        parent: TaskId,
        target: WaitTarget,
        _options: u32,
    ) -> Result<WaitResult, ProcessError> {
        let parent_index = self.index(parent)?;
        if self.tasks[parent_index].state != TaskState::Running {
            return Err(ProcessError::InvalidState);
        }
        let parent_pid = self.tasks[parent_index].tgid;
        let child = self.tasks.iter().position(|task| {
            self.is_waitable_child(task, parent_pid, target)
                && matches!(task.state, TaskState::Exited(_) | TaskState::Signaled(_))
        });
        if let Some(index) = child {
            let task = self.tasks[index];
            let status = match task.state {
                TaskState::Exited(code) => ChildStatus::Exited(code),
                TaskState::Signaled(signal) => ChildStatus::Signaled(signal),
                _ => return Err(ProcessError::InvalidState),
            };
            self.tasks[index] = Task::empty();
            return Ok(WaitResult {
                child: task.id,
                status,
            });
        }
        if let WaitTarget::Specific(pid) = target {
            if !self.tasks.iter().any(|task| {
                task.occupied
                    && task.parent == parent_pid
                    && task.id.pid == pid
                    && task.id.pid == task.tgid
            }) {
                return Err(ProcessError::NotChild);
            }
        }
        Err(ProcessError::NoExitedChild)
    }

    pub fn set_process_group(&mut self, id: TaskId, group: u32) -> Result<(), ProcessError> {
        let index = self.index(id)?;
        if group == 0 {
            return Err(ProcessError::InvalidTask);
        }
        self.tasks[index].process_group = group;
        Ok(())
    }

    /// `setpgid` acts on processes: `0` is the caller's process, a pid that
    /// names another thread is refused, and every thread of the target
    /// follows. Returns the target's leader.
    pub fn set_process_group_for(
        &mut self,
        caller: TaskId,
        target_pid: u32,
        group: u32,
    ) -> Result<TaskId, ProcessError> {
        let caller_index = self.index(caller)?;
        let caller_task = self.tasks[caller_index];
        let target_pid = if target_pid == 0 {
            caller_task.tgid
        } else {
            target_pid
        };
        let target_index = self
            .tasks
            .iter()
            .position(|task| task.occupied && task.id.pid == target_pid)
            .ok_or(ProcessError::InvalidTask)?;
        let target = self.tasks[target_index];
        if target.id.pid != target.tgid {
            return Err(ProcessError::InvalidState);
        }
        if target.tgid != caller_task.tgid && target.parent != caller_task.tgid {
            return Err(ProcessError::PermissionDenied);
        }
        if target.session != caller_task.session || target.session == target.id.pid {
            return Err(ProcessError::PermissionDenied);
        }
        let group = if group == 0 { target.id.pid } else { group };
        let group_exists = group == target.id.pid
            || self.tasks.iter().any(|task| {
                task.occupied && task.session == target.session && task.process_group == group
            });
        if !group_exists {
            return Err(ProcessError::PermissionDenied);
        }
        for task in &mut self.tasks {
            if task.occupied && task.tgid == target.tgid {
                task.process_group = group;
            }
        }
        Ok(target.id)
    }

    pub fn process_group_in_session(
        &self,
        caller: TaskId,
        group: u32,
    ) -> Result<bool, ProcessError> {
        let caller = self.tasks[self.index(caller)?];
        Ok(group != 0
            && self.tasks.iter().any(|task| {
                task.occupied && task.session == caller.session && task.process_group == group
            }))
    }

    /// `setsid` acts for the caller's process: every thread gets its tgid.
    pub fn create_session(&mut self, id: TaskId) -> Result<u32, ProcessError> {
        let index = self.index(id)?;
        let tgid = self.tasks[index].tgid;
        if self.tasks[index].process_group == tgid {
            return Err(ProcessError::PermissionDenied);
        }
        for task in &mut self.tasks {
            if task.occupied && task.tgid == tgid {
                task.session = tgid;
                task.process_group = tgid;
            }
        }
        Ok(tgid)
    }

    pub fn credentials_mut(&mut self, id: TaskId) -> Result<&mut Credentials, ProcessError> {
        let index = self.index(id)?;
        Ok(&mut self.tasks[index].credentials)
    }

    pub fn set_signal_mask(&mut self, id: TaskId, mask: u64) -> Result<(), ProcessError> {
        let index = self.index(id)?;
        // Linux silently drops SIGKILL and SIGSTOP from any requested mask.
        self.tasks[index].signal_mask = mask & !UNBLOCKABLE_SIGNALS;
        Ok(())
    }

    pub fn signal(&mut self, target: TaskId, signal: u8) -> Result<(), ProcessError> {
        if signal == 0 || signal > MAX_SIGNAL {
            return Err(ProcessError::InvalidSignal);
        }
        let index = self.index(target)?;
        if self.tasks[index].state != TaskState::Running {
            return Err(ProcessError::InvalidState);
        }
        self.tasks[index].pending_signals |= 1u64 << (signal - 1);
        Ok(())
    }

    pub fn set_signal_action(
        &mut self,
        id: TaskId,
        signal: u8,
        action: SignalAction,
    ) -> Result<(), ProcessError> {
        if signal == 0 || signal > MAX_SIGNAL || UNBLOCKABLE_SIGNALS & (1u64 << (signal - 1)) != 0 {
            return Err(ProcessError::InvalidSignal);
        }
        let index = self.index(id)?;
        self.tasks[index].signal_actions[signal as usize - 1] = action;
        Ok(())
    }

    pub fn signal_action(&self, id: TaskId, signal: u8) -> Result<SignalAction, ProcessError> {
        if signal == 0 || signal > MAX_SIGNAL {
            return Err(ProcessError::InvalidSignal);
        }
        let index = self.index(id)?;
        Ok(self.tasks[index].signal_actions[signal as usize - 1])
    }

    pub fn next_signal(&mut self, id: TaskId) -> Result<Option<u8>, ProcessError> {
        let index = self.index(id)?;
        let deliverable = self.tasks[index].pending_signals & !self.tasks[index].signal_mask;
        if deliverable == 0 {
            return Ok(None);
        }
        let signal = deliverable.trailing_zeros() as u8 + 1;
        self.tasks[index].pending_signals &= !(1u64 << (signal - 1));
        Ok(Some(signal))
    }

    pub fn begin_signal(&mut self, id: TaskId) -> Result<Option<SignalDelivery>, ProcessError> {
        let Some(signal) = self.next_signal(id)? else {
            return Ok(None);
        };
        let index = self.index(id)?;
        let task = &mut self.tasks[index];
        let delivery = match task.signal_actions[signal as usize - 1] {
            SignalAction::Default => SignalDelivery::Default(signal),
            SignalAction::Ignore => SignalDelivery::Ignored(signal),
            SignalAction::Handler(address) => {
                if task.signal_frame_active {
                    task.pending_signals |= 1u64 << (signal - 1);
                    return Err(ProcessError::InvalidState);
                }
                task.signal_frame_active = true;
                task.saved_signal_mask = task.signal_mask;
                task.signal_mask |= 1u64 << (signal - 1);
                SignalDelivery::Handler { signal, address }
            }
        };
        Ok(Some(delivery))
    }

    pub fn signal_return(&mut self, id: TaskId) -> Result<(), ProcessError> {
        let index = self.index(id)?;
        let task = &mut self.tasks[index];
        if !task.signal_frame_active {
            return Err(ProcessError::InvalidState);
        }
        task.signal_mask = task.saved_signal_mask;
        task.saved_signal_mask = 0;
        task.signal_frame_active = false;
        Ok(())
    }

    pub fn blocking_interrupted(&self, id: TaskId) -> Result<bool, ProcessError> {
        let task = self.tasks[self.index(id)?];
        Ok(task.pending_signals & !task.signal_mask != 0)
    }

    pub fn shutdown(&mut self, status: i32) -> usize {
        let mut stopped = 0;
        for task in &mut self.tasks {
            if task.occupied && task.state == TaskState::Running {
                task.state = TaskState::Exited(status);
                stopped += 1;
            }
        }
        stopped
    }

    pub fn reap_all(&mut self) -> usize {
        let mut reaped = 0;
        for task in &mut self.tasks {
            if task.occupied && matches!(task.state, TaskState::Exited(_) | TaskState::Signaled(_))
            {
                *task = Task::empty();
                reaped += 1;
            }
        }
        reaped
    }

    pub fn active(&self) -> usize {
        self.tasks.iter().filter(|task| task.occupied).count()
    }

    /// Processes, ended ones not yet waited for included, without their
    /// further threads.
    pub fn active_processes(&self) -> usize {
        self.tasks
            .iter()
            .filter(|task| task.occupied && task.id.pid == task.tgid)
            .count()
    }

    /// Whether creating `new` would exceed `max_processes` or `max_threads`,
    /// which counts every task, a process's first thread included. Ended
    /// processes count until they are waited for, as in the kernel. The
    /// `creating` counts are of admitted tasks that are not in the table yet; a
    /// thread among them takes no process place.
    pub fn limit_reached(
        &self,
        new: NewTask,
        creating_processes: usize,
        creating_threads: usize,
        max_processes: u64,
        max_threads: u64,
    ) -> bool {
        (self.active() + creating_processes + creating_threads) as u64 >= max_threads
            || new == NewTask::Process
                && (self.active_processes() + creating_processes) as u64 >= max_processes
    }

    pub fn views(&self, output: &mut [TaskView]) -> usize {
        let mut count = 0usize;
        for task in self.tasks.iter().filter(|task| task.occupied) {
            if count == output.len() {
                break;
            }
            output[count] = TaskView {
                id: task.id,
                tgid: task.tgid,
                parent: task.parent,
                process_group: task.process_group,
                session: task.session,
                state: task.state,
                credentials: task.credentials,
                exec_epoch: task.exec_epoch,
            };
            count += 1;
        }
        count
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct VirtualClock {
    monotonic_ns: u64,
    realtime_offset_ns: i64,
}

impl Default for VirtualClock {
    fn default() -> Self {
        Self::new()
    }
}

impl VirtualClock {
    pub const fn new() -> Self {
        Self {
            monotonic_ns: 0,
            realtime_offset_ns: 0,
        }
    }

    pub const fn monotonic_ns(&self) -> u64 {
        self.monotonic_ns
    }

    pub fn realtime_ns(&self) -> Result<u64, ProcessError> {
        if self.realtime_offset_ns >= 0 {
            self.monotonic_ns
                .checked_add(self.realtime_offset_ns as u64)
                .ok_or(ProcessError::CounterOverflow)
        } else {
            self.monotonic_ns
                .checked_sub(self.realtime_offset_ns.unsigned_abs())
                .ok_or(ProcessError::InvalidTimer)
        }
    }

    pub fn set_realtime_ns(&mut self, value: u64) -> Result<(), ProcessError> {
        let difference = value as i128 - self.monotonic_ns as i128;
        self.realtime_offset_ns = difference
            .try_into()
            .map_err(|_| ProcessError::InvalidTimer)?;
        Ok(())
    }

    pub fn advance(&mut self, nanoseconds: u64) -> Result<u64, ProcessError> {
        self.monotonic_ns = self
            .monotonic_ns
            .checked_add(nanoseconds)
            .ok_or(ProcessError::CounterOverflow)?;
        Ok(self.monotonic_ns)
    }
}

#[derive(Clone, Copy)]
struct Timer {
    active: bool,
    id: u32,
    deadline_ns: u64,
    interval_ns: u64,
    expirations: u64,
}

impl Timer {
    const fn empty() -> Self {
        Self {
            active: false,
            id: 0,
            deadline_ns: 0,
            interval_ns: 0,
            expirations: 0,
        }
    }
}

pub struct TimerTable<const TIMERS: usize> {
    timers: [Timer; TIMERS],
    next_id: u32,
}

impl<const TIMERS: usize> Default for TimerTable<TIMERS> {
    fn default() -> Self {
        Self::new()
    }
}

impl<const TIMERS: usize> TimerTable<TIMERS> {
    pub const fn new() -> Self {
        Self {
            timers: [Timer::empty(); TIMERS],
            next_id: 1,
        }
    }

    pub fn create(&mut self) -> Result<u32, ProcessError> {
        let timer = self
            .timers
            .iter_mut()
            .find(|timer| !timer.active)
            .ok_or(ProcessError::TimerFull)?;
        let id = self.next_id;
        self.next_id = self.next_id.checked_add(1).ok_or(ProcessError::TimerFull)?;
        *timer = Timer {
            active: true,
            id,
            deadline_ns: 0,
            interval_ns: 0,
            expirations: 0,
        };
        Ok(id)
    }

    fn timer_mut(&mut self, id: u32) -> Result<&mut Timer, ProcessError> {
        self.timers
            .iter_mut()
            .find(|timer| timer.active && timer.id == id)
            .ok_or(ProcessError::InvalidTimer)
    }

    pub fn arm(
        &mut self,
        id: u32,
        now_ns: u64,
        initial_ns: u64,
        interval_ns: u64,
    ) -> Result<(), ProcessError> {
        if initial_ns == 0 {
            return Err(ProcessError::InvalidTimer);
        }
        let timer = self.timer_mut(id)?;
        timer.deadline_ns = now_ns
            .checked_add(initial_ns)
            .ok_or(ProcessError::InvalidTimer)?;
        timer.interval_ns = interval_ns;
        timer.expirations = 0;
        Ok(())
    }

    pub fn update(&mut self, now_ns: u64) {
        for timer in &mut self.timers {
            if !timer.active || timer.deadline_ns == 0 || now_ns < timer.deadline_ns {
                continue;
            }
            match (now_ns - timer.deadline_ns).checked_div(timer.interval_ns) {
                None => {
                    timer.expirations = timer.expirations.saturating_add(1);
                    timer.deadline_ns = 0;
                }
                Some(periods) => {
                    let count = 1 + periods;
                    timer.expirations = timer.expirations.saturating_add(count);
                    timer.deadline_ns = timer
                        .deadline_ns
                        .saturating_add(count.saturating_mul(timer.interval_ns));
                }
            }
        }
    }

    pub fn read(&mut self, id: u32) -> Result<u64, ProcessError> {
        let timer = self.timer_mut(id)?;
        if timer.expirations == 0 {
            return Err(ProcessError::WouldBlock);
        }
        let count = timer.expirations;
        timer.expirations = 0;
        Ok(count)
    }

    pub fn close(&mut self, id: u32) -> Result<(), ProcessError> {
        *self.timer_mut(id)? = Timer::empty();
        Ok(())
    }
}

pub const EVENT_READ: u32 = 1;
pub const EVENT_WRITE: u32 = 2;

#[derive(Clone, Copy)]
struct EventInterest {
    active: bool,
    descriptor: u32,
    events: u32,
}

impl EventInterest {
    const fn empty() -> Self {
        Self {
            active: false,
            descriptor: 0,
            events: 0,
        }
    }
}

pub struct EventPoll<const ENTRIES: usize> {
    entries: [EventInterest; ENTRIES],
}

impl<const ENTRIES: usize> Default for EventPoll<ENTRIES> {
    fn default() -> Self {
        Self::new()
    }
}

impl<const ENTRIES: usize> EventPoll<ENTRIES> {
    pub const fn new() -> Self {
        Self {
            entries: [EventInterest::empty(); ENTRIES],
        }
    }

    pub fn add(&mut self, descriptor: u32, events: u32) -> Result<(), ProcessError> {
        if descriptor == 0 || events == 0 || events & !(EVENT_READ | EVENT_WRITE) != 0 {
            return Err(ProcessError::InvalidEvent);
        }
        if self
            .entries
            .iter()
            .any(|entry| entry.active && entry.descriptor == descriptor)
        {
            return Err(ProcessError::InvalidEvent);
        }
        let entry = self
            .entries
            .iter_mut()
            .find(|entry| !entry.active)
            .ok_or(ProcessError::EventLimit)?;
        *entry = EventInterest {
            active: true,
            descriptor,
            events,
        };
        Ok(())
    }

    pub fn ready(&self, descriptor: u32, available: u32) -> Result<u32, ProcessError> {
        let entry = self
            .entries
            .iter()
            .find(|entry| entry.active && entry.descriptor == descriptor)
            .ok_or(ProcessError::InvalidEvent)?;
        Ok(entry.events & available)
    }

    pub fn remove(&mut self, descriptor: u32) -> Result<(), ProcessError> {
        let entry = self
            .entries
            .iter_mut()
            .find(|entry| entry.active && entry.descriptor == descriptor)
            .ok_or(ProcessError::InvalidEvent)?;
        *entry = EventInterest::empty();
        Ok(())
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct EventFd {
    counter: u64,
    semaphore: bool,
}

impl EventFd {
    pub const fn new(initial: u64, semaphore: bool) -> Self {
        Self {
            counter: initial,
            semaphore,
        }
    }

    pub fn write(&mut self, value: u64) -> Result<(), ProcessError> {
        if value == u64::MAX {
            return Err(ProcessError::InvalidState);
        }
        self.counter = self
            .counter
            .checked_add(value)
            .ok_or(ProcessError::CounterOverflow)?;
        Ok(())
    }

    pub fn read(&mut self) -> Result<u64, ProcessError> {
        if self.counter == 0 {
            return Err(ProcessError::WouldBlock);
        }
        if self.semaphore {
            self.counter -= 1;
            Ok(1)
        } else {
            let value = self.counter;
            self.counter = 0;
            Ok(value)
        }
    }
}

#[derive(Clone, Copy)]
struct FutexWaiter {
    active: bool,
    task: TaskId,
    address: u64,
}

impl FutexWaiter {
    const fn empty() -> Self {
        Self {
            active: false,
            task: TaskId {
                pid: 0,
                generation: 0,
            },
            address: 0,
        }
    }
}

pub struct FutexTable<const WAITERS: usize> {
    waiters: [FutexWaiter; WAITERS],
}

impl<const WAITERS: usize> Default for FutexTable<WAITERS> {
    fn default() -> Self {
        Self::new()
    }
}

impl<const WAITERS: usize> FutexTable<WAITERS> {
    pub const fn new() -> Self {
        Self {
            waiters: [FutexWaiter::empty(); WAITERS],
        }
    }

    pub fn wait(
        &mut self,
        task: TaskId,
        address: u64,
        observed: u32,
        expected: u32,
    ) -> Result<(), ProcessError> {
        if address & 3 != 0 {
            return Err(ProcessError::InvalidFutex);
        }
        if observed != expected {
            return Err(ProcessError::WouldBlock);
        }
        let slot = self
            .waiters
            .iter_mut()
            .find(|waiter| !waiter.active)
            .ok_or(ProcessError::FutexFull)?;
        *slot = FutexWaiter {
            active: true,
            task,
            address,
        };
        Ok(())
    }

    pub fn wake(
        &mut self,
        address: u64,
        maximum: usize,
        output: &mut [TaskId],
    ) -> Result<usize, ProcessError> {
        if address & 3 != 0 {
            return Err(ProcessError::InvalidFutex);
        }
        let limit = core::cmp::min(maximum, output.len());
        let mut count = 0;
        for waiter in &mut self.waiters {
            if count == limit {
                break;
            }
            if waiter.active && waiter.address == address {
                output[count] = waiter.task;
                *waiter = FutexWaiter::empty();
                count += 1;
            }
        }
        Ok(count)
    }

    pub fn remove_task(&mut self, task: TaskId) {
        for waiter in &mut self.waiters {
            if waiter.active && waiter.task == task {
                *waiter = FutexWaiter::empty();
            }
        }
    }
}

/// Descriptor kinds tracked by native process supervision.
///
/// The host performs pipe, dup, and close operations. `PipeSpace` mirrors
/// their results to validate descriptor access and follow fork, CLONE_FILES,
/// exec, and task exit. It tracks pipe ends and aliases of inherited stdio;
/// ordinary file descriptors are not represented.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum FdKind {
    PipeRead,
    PipeWrite,
    External,
}

/// One tracked descriptor: the tracee-visible fd number, what it names, the
/// pipe object id (`0` for [`FdKind::External` aliases of pre-supervision
/// stdio), the stdio number an [`FdKind::External`] alias names (`0` for
/// pipe ends), and whether exec closes it. The origin survives chained
/// duplication, so an alias keeps the access rule of the stdio it names.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct FdEntry {
    pub fd: u32,
    pub kind: FdKind,
    pub pipe: u32,
    pub origin: u32,
    pub cloexec: bool,
}

#[derive(Clone, Copy)]
struct PipeObject {
    live: bool,
    ends: u32,
}

impl PipeObject {
    const fn empty() -> Self {
        Self {
            live: false,
            ends: 0,
        }
    }
}

#[derive(Clone, Copy)]
struct TaskDescriptors<const FDS: usize, const MEMBERS: usize> {
    used: bool,
    members: [u32; MEMBERS],
    entries: [Option<FdEntry>; FDS],
}

impl<const FDS: usize, const MEMBERS: usize> TaskDescriptors<FDS, MEMBERS> {
    const fn empty() -> Self {
        Self {
            used: false,
            members: [0; MEMBERS],
            entries: [None; FDS],
        }
    }
}

/// Supervisor-owned descriptor mirror: per-task fd entries plus the pipe
/// objects they name. Keyed by virtual pid; sized to the supervision loop's
/// task table. Every mutation follows a host outcome the loop observed, so
/// the mirror never invents a descriptor the kernel does not have.
pub struct PipeSpace<const TASKS: usize, const FDS: usize, const PIPES: usize> {
    tasks: [TaskDescriptors<FDS, TASKS>; TASKS],
    pipes: [PipeObject; PIPES],
}

impl<const TASKS: usize, const FDS: usize, const PIPES: usize> Default
    for PipeSpace<TASKS, FDS, PIPES>
{
    fn default() -> Self {
        Self::new()
    }
}

impl<const TASKS: usize, const FDS: usize, const PIPES: usize> PipeSpace<TASKS, FDS, PIPES> {
    pub const fn new() -> Self {
        Self {
            tasks: [TaskDescriptors::empty(); TASKS],
            pipes: [PipeObject::empty(); PIPES],
        }
    }

    fn task_index(&self, task: u32) -> Option<usize> {
        self.tasks
            .iter()
            .position(|slot| slot.used && slot.members.contains(&task))
    }

    fn task_or_alloc(&mut self, task: u32) -> Result<usize, ProcessError> {
        if let Some(index) = self.task_index(task) {
            return Ok(index);
        }
        let index = self
            .tasks
            .iter()
            .position(|slot| !slot.used)
            .ok_or(ProcessError::TableFull)?;
        self.tasks[index].used = true;
        self.tasks[index].members[0] = task;
        Ok(index)
    }

    fn pipe_alloc(&mut self) -> Result<usize, ProcessError> {
        self.pipes
            .iter()
            .position(|pipe| !pipe.live)
            .ok_or(ProcessError::PipeFull)
    }

    fn retain(&mut self, pipe: u32) {
        if pipe == 0 {
            return;
        }
        let index = pipe as usize - 1;
        if index < PIPES && self.pipes[index].live {
            self.pipes[index].ends += 1;
        }
    }

    fn release(&mut self, entry: FdEntry) {
        if entry.kind == FdKind::External || entry.pipe == 0 {
            return;
        }
        let index = entry.pipe as usize - 1;
        if index < PIPES && self.pipes[index].live && self.pipes[index].ends > 0 {
            self.pipes[index].ends -= 1;
            if self.pipes[index].ends == 0 {
                self.pipes[index] = PipeObject::empty();
            }
        }
    }

    fn evict(&mut self, slot: usize, fd: u32) {
        if let Some(position) = self.tasks[slot]
            .entries
            .iter()
            .position(|entry| entry.is_some_and(|entry| entry.fd == fd))
        {
            if let Some(previous) = self.tasks[slot].entries[position].take() {
                self.release(previous);
            }
        }
    }

    /// What a task's descriptor names, or `None` for untracked numbers
    /// (stdio the tracee held before supervision, or nothing at all). The
    /// supervision loop gates reads/writes on this: tracked ends and stdio
    /// execute on the host, writes through a stdio alias follow the rule of
    /// its [`FdEntry::origin`], anything else fails closed.
    pub fn lookup(&self, task: u32, fd: u32) -> Option<FdEntry> {
        let index = self.task_index(task)?;
        self.tasks[index].entries.iter().find_map(|entry| {
            entry.and_then(|entry| if entry.fd == fd { Some(entry) } else { None })
        })
    }

    /// Record a pipe pair the host just created. Both numbers must be fresh:
    /// the kernel returns the lowest free descriptors, so a tracked number
    /// here means the mirror is corrupt and the loop must fail honestly.
    pub fn create_pipe(
        &mut self,
        task: u32,
        read_fd: u32,
        write_fd: u32,
        cloexec: bool,
    ) -> Result<u32, ProcessError> {
        if self.lookup(task, read_fd).is_some() || self.lookup(task, write_fd).is_some() {
            return Err(ProcessError::InvalidState);
        }
        let slot = self.task_or_alloc(task)?;
        let free = self.tasks[slot]
            .entries
            .iter()
            .filter(|entry| entry.is_none())
            .count();
        if free < 2 {
            return Err(ProcessError::DescriptorFull);
        }
        let pipe = self.pipe_alloc()?;
        let id = pipe as u32 + 1;
        self.pipes[pipe] = PipeObject {
            live: true,
            ends: 2,
        };
        let mut placed = 0;
        for entry in self.tasks[slot].entries.iter_mut() {
            if entry.is_none() {
                *entry = Some(if placed == 0 {
                    FdEntry {
                        fd: read_fd,
                        kind: FdKind::PipeRead,
                        pipe: id,
                        origin: 0,
                        cloexec,
                    }
                } else {
                    FdEntry {
                        fd: write_fd,
                        kind: FdKind::PipeWrite,
                        pipe: id,
                        origin: 0,
                        cloexec,
                    }
                });
                placed += 1;
                if placed == 2 {
                    break;
                }
            }
        }
        Ok(id)
    }

    /// Record a duplication the host just performed: `dup`, `dup2`, `dup3`,
    /// or `fcntl` `F_DUPFD`/`F_DUPFD_CLOEXEC`. The source is either a tracked
    /// end (same object, retained) or pre-supervision stdio (an
    /// [`FdKind::External`] alias). A previous occupant at the target number
    /// is closed first, exactly like the kernel did. `old == new` is a
    /// no-op: host success already proved the number valid.
    pub fn duplicate(
        &mut self,
        task: u32,
        old_fd: u32,
        new_fd: u32,
        cloexec: bool,
    ) -> Result<(), ProcessError> {
        if old_fd == new_fd {
            return Ok(());
        }
        let source = match self.lookup(task, old_fd) {
            Some(entry) => FdEntry {
                fd: new_fd,
                kind: entry.kind,
                pipe: entry.pipe,
                origin: entry.origin,
                cloexec,
            },
            None if old_fd <= 2 => FdEntry {
                fd: new_fd,
                kind: FdKind::External,
                pipe: 0,
                origin: old_fd,
                cloexec,
            },
            None => return Err(ProcessError::InvalidState),
        };
        let slot = self.task_or_alloc(task)?;
        let occupied = self.tasks[slot]
            .entries
            .iter()
            .any(|entry| entry.is_some_and(|entry| entry.fd == new_fd));
        if !occupied && self.tasks[slot].entries.iter().all(|entry| entry.is_some()) {
            return Err(ProcessError::DescriptorFull);
        }
        self.evict(slot, new_fd);
        if source.pipe != 0 {
            self.retain(source.pipe);
        }
        let position = self.tasks[slot]
            .entries
            .iter()
            .position(|entry| entry.is_none())
            .ok_or(ProcessError::DescriptorFull)?;
        self.tasks[slot].entries[position] = Some(source);
        Ok(())
    }

    /// Drop one descriptor after the host closed it. Returns whether a
    /// tracked end was released; untracked numbers (plain stdio closes the
    /// host also performed) are a silent no-op.
    pub fn close(&mut self, task: u32, fd: u32) -> Result<bool, ProcessError> {
        let Some(slot) = self.task_index(task) else {
            return Ok(false);
        };
        let Some(position) = self.tasks[slot]
            .entries
            .iter()
            .position(|entry| entry.is_some_and(|entry| entry.fd == fd))
        else {
            return Ok(false);
        };
        if let Some(entry) = self.tasks[slot].entries[position].take() {
            self.release(entry);
            return Ok(true);
        }
        Ok(false)
    }

    /// Follow an `F_SETFD` the host performed. Untracked numbers have no
    /// mirror entry and need none: the kernel holds their real flag.
    pub fn set_cloexec(&mut self, task: u32, fd: u32, cloexec: bool) -> Result<(), ProcessError> {
        let Some(slot) = self.task_index(task) else {
            return Ok(());
        };
        for entry in self.tasks[slot].entries.iter_mut().flatten() {
            if entry.fd == fd {
                entry.cloexec = cloexec;
                break;
            }
        }
        Ok(())
    }

    /// Copy the host descriptor table on fork (without CLONE_FILES).
    pub fn inherit(&mut self, child: u32, parent: u32) -> Result<(), ProcessError> {
        let Some(parent_slot) = self.task_index(parent) else {
            return Ok(());
        };
        let entries = self.tasks[parent_slot].entries;
        self.release_task(child);
        let child_slot = self.task_or_alloc(child)?;
        self.tasks[child_slot].entries = entries;
        for entry in entries.iter().flatten() {
            self.retain(entry.pipe);
        }
        Ok(())
    }

    /// CLONE_FILES shares one table, including mutations made after clone.
    pub fn share(&mut self, child: u32, parent: u32) -> Result<(), ProcessError> {
        let slot = self.task_or_alloc(parent)?;
        let member = self.tasks[slot]
            .members
            .iter_mut()
            .find(|member| **member == 0)
            .ok_or(ProcessError::TableFull)?;
        *member = child;
        Ok(())
    }

    /// Exec unshares files before closing CLOEXEC descriptors.
    pub fn unshare(&mut self, task: u32) -> Result<(), ProcessError> {
        let Some(slot) = self.task_index(task) else {
            return Ok(());
        };
        if self.tasks[slot]
            .members
            .iter()
            .filter(|member| **member != 0)
            .count()
            > 1
        {
            self.inherit(task, task)?;
        }
        Ok(())
    }

    /// Follow the host tid change when a non-leader thread executes.
    pub fn rename_task(&mut self, old: u32, new: u32) {
        if let Some(slot) = self.task_index(old) {
            for member in &mut self.tasks[slot].members {
                if *member == old {
                    *member = new;
                }
            }
        }
    }

    /// Drop every close-on-exec end after the host closed them during
    /// executable replacement, after unsharing the exec'ing task's table.
    /// Returns the count dropped for the audit line.
    pub fn exec_scrub(&mut self, task: u32) -> u32 {
        let Some(slot) = self.task_index(task) else {
            return 0;
        };
        let mut closed = [None; FDS];
        let mut count = 0;
        for entry in self.tasks[slot].entries.iter_mut() {
            if entry.is_some_and(|entry| entry.cloexec) {
                closed[count] = entry.take();
                count += 1;
            }
        }
        for entry in closed.iter().take(count).flatten() {
            self.release(*entry);
        }
        count as u32
    }

    /// Release one table owner; descriptors survive while another owner lives.
    pub fn release_task(&mut self, task: u32) {
        let Some(slot) = self.task_index(task) else {
            return;
        };
        for member in &mut self.tasks[slot].members {
            if *member == task {
                *member = 0;
            }
        }
        if self.tasks[slot].members.iter().any(|member| *member != 0) {
            return;
        }
        let entries = self.tasks[slot].entries;
        for entry in entries.iter().flatten() {
            self.release(*entry);
        }
        self.tasks[slot] = TaskDescriptors::empty();
    }

    /// Ends still open on a pipe object: the last-close check. Unknown or
    /// reaped pipes report zero.
    pub fn pipe_ends(&self, pipe: u32) -> u32 {
        if pipe == 0 {
            return 0;
        }
        let index = pipe as usize - 1;
        if index < PIPES && self.pipes[index].live {
            self.pipes[index].ends
        } else {
            0
        }
    }

    /// Live pipe objects, for leak-check diagnostics.
    pub fn active_pipes(&self) -> usize {
        self.pipes.iter().filter(|pipe| pipe.live).count()
    }

    /// Tracked descriptors held by one task, for leak-check diagnostics.
    pub fn task_fds(&self, task: u32) -> usize {
        let Some(slot) = self.task_index(task) else {
            return 0;
        };
        self.tasks[slot]
            .entries
            .iter()
            .filter(|entry| entry.is_some())
            .count()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn signal_boundary_accepts_max_signal_and_rejects_65_and_zero() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let child = table.fork(init).unwrap();
        assert_eq!(table.signaled(child, MAX_SIGNAL), Ok(()));
        assert_eq!(
            table
                .wait(init, WaitTarget::Specific(child.pid), 0)
                .unwrap()
                .status,
            ChildStatus::Signaled(MAX_SIGNAL)
        );
        let other = table.fork(init).unwrap();
        assert_eq!(table.signal(other, MAX_SIGNAL), Ok(()));
        assert!(table.signal(other, MAX_SIGNAL + 1).is_err());
        assert!(table.signaled(other, MAX_SIGNAL + 1).is_err());
        assert_eq!(table.signaled(other, 0), Err(ProcessError::InvalidSignal));
    }

    #[test]
    fn set_gid_allows_root_or_same_gid_and_denies_otherwise() {
        // root may adopt any gid
        let mut root = Credentials::root();
        assert!(root.set_gid(500).is_ok());
        // an unprivileged caller may only reassert its current gid
        let mut user = Credentials::unprivileged(1000, 0);
        assert!(user.set_gid(0).is_ok());
        assert!(matches!(
            user.set_gid(7777),
            Err(ProcessError::PermissionDenied)
        ));
    }

    #[test]
    fn wait_by_group_reaps_only_children_in_that_group() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let in_group = table.fork(init).unwrap();
        let out_of_group = table.fork(init).unwrap();
        table.set_process_group(in_group, 77).unwrap();
        table.exit(out_of_group, 5).unwrap();
        assert_eq!(
            table.wait(init, WaitTarget::Group(77), 0),
            Err(ProcessError::NoExitedChild)
        );
        table.exit(in_group, 9).unwrap();
        assert_eq!(
            table.wait(init, WaitTarget::Group(77), 0).unwrap().status,
            ChildStatus::Exited(9)
        );
    }

    #[test]
    fn has_waitable_child_reports_children_and_rejects_dead_parent() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let child = table.fork(init).unwrap();
        assert_eq!(
            table.has_waitable_child(init, WaitTarget::Specific(child.pid)),
            Ok(true)
        );
        assert_eq!(
            table.has_waitable_child(init, WaitTarget::Specific(999)),
            Ok(false)
        );
        table.exit(init, 0).unwrap();
        assert_eq!(
            table.has_waitable_child(init, WaitTarget::Specific(child.pid)),
            Err(ProcessError::InvalidState)
        );
    }

    #[test]
    fn a_zombie_keeps_its_reported_outcome_against_late_signals() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let child = table.fork(init).unwrap();
        table.exit(child, 7).unwrap();
        assert_eq!(table.signaled(child, 15), Err(ProcessError::InvalidState));
        assert_eq!(
            table
                .wait(init, WaitTarget::Specific(child.pid), 0)
                .unwrap()
                .status,
            ChildStatus::Exited(7)
        );
    }

    #[test]
    fn process_lifecycle_uses_virtual_generation_safe_identity() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        assert_eq!(init.pid, 1);
        let child = table.fork(init).unwrap();
        assert_eq!(table.view(child).unwrap().parent, 1);
        assert_eq!(table.exec(child), Ok(1));
        table.exit(child, 17).unwrap();
        assert_eq!(
            table
                .wait(init, WaitTarget::Specific(child.pid), 0)
                .unwrap()
                .status,
            ChildStatus::Exited(17)
        );
        assert_eq!(table.view(child), Err(ProcessError::InvalidTask));
        let replacement = table.fork(init).unwrap();
        assert_ne!(replacement, child);
        assert!(replacement.pid > child.pid);
    }

    #[test]
    fn exited_parent_hands_children_and_their_threads_to_init() {
        let mut table: ProcessTable<6> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let parent = table.fork(init).unwrap();
        let child = table.fork(parent).unwrap();
        let child_thread = table.clone_thread(child).unwrap();
        table.exit(parent, 37).unwrap();
        assert_eq!(table.view(child).unwrap().parent, init.pid);
        assert_eq!(table.view(child_thread).unwrap().parent, init.pid);
        assert_eq!(
            table
                .wait(init, WaitTarget::Specific(parent.pid), 0)
                .unwrap()
                .status,
            ChildStatus::Exited(37)
        );
        table.exit(child_thread, 0).unwrap();
        table.reap_thread(child_thread).unwrap();
        table.exit(child, 23).unwrap();
        assert_eq!(
            table
                .wait(init, WaitTarget::Specific(child.pid), 0)
                .unwrap()
                .status,
            ChildStatus::Exited(23)
        );
    }

    #[test]
    fn signaled_parent_hands_children_to_init() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let parent = table.fork(init).unwrap();
        let child = table.fork(parent).unwrap();
        table.signaled(parent, 9).unwrap();
        assert_eq!(table.view(child).unwrap().parent, init.pid);
        table.exit(child, 23).unwrap();
        assert_eq!(
            table
                .wait(init, WaitTarget::Specific(child.pid), 0)
                .unwrap()
                .status,
            ChildStatus::Exited(23)
        );
    }

    #[test]
    fn init_reaps_a_child_that_exited_before_its_parent() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let parent = table.fork(init).unwrap();
        let child = table.fork(parent).unwrap();
        table.exit(child, 5).unwrap();
        table.exit(parent, 0).unwrap();
        assert_eq!(
            table
                .wait(init, WaitTarget::Specific(child.pid), 0)
                .unwrap()
                .status,
            ChildStatus::Exited(5)
        );
        assert_eq!(table.view(child), Err(ProcessError::InvalidTask));
    }

    #[test]
    fn children_stay_with_their_process_while_a_thread_runs() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let parent = table.fork(init).unwrap();
        let parent_thread = table.clone_thread(parent).unwrap();
        // A fork from a thread belongs to its process, not to the thread.
        let child = table.fork(parent_thread).unwrap();
        assert_eq!(table.view(child).unwrap().parent, parent.pid);
        table.exit(parent, 0).unwrap();
        assert_eq!(table.view(child).unwrap().parent, parent.pid);
        table.signaled(parent_thread, 9).unwrap();
        assert_eq!(table.view(child).unwrap().parent, init.pid);
    }

    #[test]
    fn grandchildren_keep_their_living_parent() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let parent = table.fork(init).unwrap();
        let child = table.fork(parent).unwrap();
        let grandchild = table.fork(child).unwrap();
        table.exit(parent, 0).unwrap();
        assert_eq!(table.view(child).unwrap().parent, init.pid);
        assert_eq!(table.view(grandchild).unwrap().parent, child.pid);
    }

    #[test]
    fn shell_code_pins_128_plus_signal_and_exit_passthrough() {
        // exited children pass their code through unchanged
        assert_eq!(ChildStatus::Exited(0).shell_code(), 0);
        assert_eq!(ChildStatus::Exited(7).shell_code(), 7);
        assert_eq!(ChildStatus::Exited(255).shell_code(), 255);
        // signaled children report the shell convention 128 + signal
        assert_eq!(ChildStatus::Signaled(1).shell_code(), 129);
        assert_eq!(ChildStatus::Signaled(9).shell_code(), 137);
        assert_eq!(ChildStatus::Signaled(15).shell_code(), 143);
        assert_eq!(ChildStatus::Signaled(64).shell_code(), 192);
    }

    #[test]
    fn an_init_thread_reaps_orphans_after_the_init_leader_exits() {
        let mut table: ProcessTable<6> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let init_thread = table.clone_thread(init).unwrap();
        let parent = table.fork(init).unwrap();
        let child = table.fork(parent).unwrap();
        table.exit(init, 0).unwrap();
        table.exit(parent, 0).unwrap();
        assert_eq!(table.view(child).unwrap().parent, init.pid);
        table.exit(child, 19).unwrap();
        assert_eq!(
            table
                .wait(init_thread, WaitTarget::Specific(child.pid), 0)
                .unwrap()
                .status,
            ChildStatus::Exited(19)
        );
    }

    #[test]
    fn active_processes_leaves_out_threads_and_keeps_zombies() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let child = table.fork(init).unwrap();
        table.clone_thread(child).unwrap();
        assert_eq!((table.active(), table.active_processes()), (3, 2));
        let short = table.fork(init).unwrap();
        table.exit(short, 0).unwrap();
        assert_eq!((table.active(), table.active_processes()), (4, 3));
    }

    #[test]
    fn a_thread_under_way_takes_a_thread_place_but_no_process_place() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        table.fork(init).unwrap();
        let reached = |new, processes, threads, max_processes, max_threads| {
            table.limit_reached(new, processes, threads, max_processes, max_threads)
        };
        // One process place is left.
        assert!(!reached(NewTask::Process, 0, 1, 3, 8));
        assert!(!reached(NewTask::Process, 0, 5, 3, 8));
        assert!(reached(NewTask::Process, 1, 0, 3, 8));
        // Threads need no process place.
        assert!(!reached(NewTask::Thread, 1, 0, 3, 8));
        // One thread place is left, and either kind takes it.
        for new in [NewTask::Process, NewTask::Thread] {
            assert!(!reached(new, 0, 0, 8, 3));
            assert!(reached(new, 0, 1, 8, 3));
            assert!(reached(new, 1, 0, 8, 3));
        }
    }

    #[test]
    fn threads_groups_and_sessions_remain_virtual() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let child = table.fork(init).unwrap();
        let thread = table.clone_thread(child).unwrap();
        assert_eq!(table.view(thread).unwrap().tgid, child.pid);
        table.set_process_group(child, 77).unwrap();
        assert_eq!(table.create_session(child), Ok(child.pid));
        assert_eq!(table.view(child).unwrap().session, child.pid);
    }

    #[test]
    fn setpgid_group_exists_requires_occupied_same_session_member() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let shell = table.fork(init).unwrap();
        let job = table.fork(shell).unwrap();
        // A group id from another session must not be joinable, even if occupied.
        let outsider = table.fork(init).unwrap();
        let other_session = table.create_session(outsider).unwrap();
        assert_ne!(other_session, shell.pid);
        assert_eq!(
            table.set_process_group_for(shell, job.pid, other_session),
            Err(ProcessError::PermissionDenied)
        );
        // An unoccupied pid is never a valid group, regardless of session.
        assert_eq!(
            table.set_process_group_for(shell, job.pid, 999),
            Err(ProcessError::PermissionDenied)
        );
        // Own-pid group remains valid (control).
        assert_eq!(
            table.set_process_group_for(shell, job.pid, job.pid),
            Ok(job)
        );
    }

    #[test]
    fn signal_action_rejects_zero_and_out_of_range_admits_max() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        assert_eq!(
            table.set_signal_action(init, 0, SignalAction::Ignore),
            Err(ProcessError::InvalidSignal)
        );
        assert_eq!(
            table.set_signal_action(init, 65, SignalAction::Ignore),
            Err(ProcessError::InvalidSignal)
        );
        assert_eq!(
            table.set_signal_action(init, 64, SignalAction::Ignore),
            Ok(())
        );
        assert_eq!(
            table.set_signal_action(init, 9, SignalAction::Ignore),
            Err(ProcessError::InvalidSignal)
        );
    }

    #[test]
    fn eventfd_semaphore_read_decrements_exactly_one() {
        let mut e = EventFd::new(3, true);
        assert_eq!(e.read(), Ok(1));
        assert_eq!(e.read(), Ok(1));
        assert_eq!(e.read(), Ok(1));
        // counter must now be zero; += or /= would leave it nonzero
        assert_eq!(e.read(), Err(ProcessError::WouldBlock));
    }

    #[test]
    fn parent_establishes_child_job_control_group() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let shell = table.fork(init).unwrap();
        let job = table.fork(shell).unwrap();
        assert_eq!(
            table.set_process_group_for(shell, job.pid, job.pid),
            Ok(job)
        );
        assert_eq!(table.view(job).unwrap().process_group, job.pid);
        assert_eq!(table.process_group_in_session(shell, job.pid), Ok(true));
        assert_eq!(table.process_group_in_session(shell, 99), Ok(false));
        assert_eq!(table.set_process_group_for(job, 0, 0), Ok(job));
        assert_eq!(
            table.set_process_group_for(init, job.pid, job.pid),
            Err(ProcessError::PermissionDenied)
        );
    }

    #[test]
    fn thread_sets_process_group_for_its_process() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let shell = table.fork(init).unwrap();
        let thread = table.clone_thread(shell).unwrap();
        let job = table.fork(shell).unwrap();
        let job_thread = table.clone_thread(job).unwrap();
        // The process's child is the caller's child, whichever thread asks,
        // and every thread of the child follows.
        assert_eq!(
            table.set_process_group_for(thread, job.pid, job.pid),
            Ok(job)
        );
        assert_eq!(table.view(job).unwrap().process_group, job.pid);
        assert_eq!(table.view(job_thread).unwrap().process_group, job.pid);
        // Pid 0 and the process's own pid both name the process, not the thread.
        assert_eq!(table.set_process_group_for(thread, 0, job.pid), Ok(shell));
        assert_eq!(table.view(shell).unwrap().process_group, job.pid);
        assert_eq!(table.view(thread).unwrap().process_group, job.pid);
        assert_eq!(
            table.set_process_group_for(thread, shell.pid, shell.pid),
            Ok(shell)
        );
        assert_eq!(table.view(shell).unwrap().process_group, shell.pid);
        assert_eq!(table.view(thread).unwrap().process_group, shell.pid);
        // A thread that leads no group is not a process, even the caller's own.
        assert_eq!(
            table.set_process_group_for(shell, thread.pid, thread.pid),
            Err(ProcessError::InvalidState)
        );
        assert_eq!(
            table.set_process_group_for(thread, thread.pid, thread.pid),
            Err(ProcessError::InvalidState)
        );
    }

    #[test]
    fn thread_creates_session_for_its_process() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let child = table.fork(init).unwrap();
        let first = table.clone_thread(child).unwrap();
        let second = table.clone_thread(child).unwrap();
        let other = table.fork(init).unwrap();
        assert_eq!(table.create_session(first), Ok(child.pid));
        for task in [child, first, second] {
            let view = table.view(task).unwrap();
            assert_eq!(view.session, child.pid);
            assert_eq!(view.process_group, child.pid);
        }
        let view = table.view(other).unwrap();
        assert_eq!((view.session, view.process_group), (init.pid, init.pid));
        // The process now leads its group, whichever thread asks again.
        assert_eq!(
            table.create_session(second),
            Err(ProcessError::PermissionDenied)
        );
    }

    #[test]
    fn virtual_credentials_never_require_host_privilege() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let child = table.fork(init).unwrap();
        let credentials = table.credentials_mut(child).unwrap();
        let alpine_login_groups = [0, 1, 2, 3, 4, 6, 10, 11, 20, 26, 27, 28];
        credentials.set_groups(&alpine_login_groups).unwrap();
        credentials.drop_capabilities(CAP_SYS_ADMIN);
        credentials.set_gid(1000).unwrap();
        credentials.set_uid(1000).unwrap();
        assert_eq!(credentials.groups(), &alpine_login_groups);
        assert_eq!(credentials.capabilities, 0);
        assert_eq!(credentials.set_uid(0), Err(ProcessError::PermissionDenied));
    }

    #[test]
    fn signals_are_masked_queued_and_delivered_deterministically() {
        let mut table: ProcessTable<2> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        table.set_signal_mask(init, 1 << (15 - 1)).unwrap();
        table.signal(init, 15).unwrap();
        table.signal(init, 2).unwrap();
        assert_eq!(table.next_signal(init), Ok(Some(2)));
        assert_eq!(table.next_signal(init), Ok(None));
        table.set_signal_mask(init, 0).unwrap();
        assert_eq!(table.next_signal(init), Ok(Some(15)));
        assert_eq!(table.signal(init, 65), Err(ProcessError::InvalidSignal));
        table
            .set_signal_action(init, 10, SignalAction::Handler(0x4000))
            .unwrap();
        assert_eq!(
            table.signal_action(init, 10),
            Ok(SignalAction::Handler(0x4000))
        );
        table.signal(init, 10).unwrap();
        assert_eq!(table.blocking_interrupted(init), Ok(true));
        assert_eq!(
            table.begin_signal(init),
            Ok(Some(SignalDelivery::Handler {
                signal: 10,
                address: 0x4000,
            }))
        );
        table.signal_return(init).unwrap();
        assert_eq!(table.signal_return(init), Err(ProcessError::InvalidState));
        table.exec(init).unwrap();
        assert_eq!(table.signal_action(init, 10), Ok(SignalAction::Default));
        assert_eq!(
            table.set_signal_action(init, 9, SignalAction::Ignore),
            Err(ProcessError::InvalidSignal)
        );
    }

    #[test]
    fn sigkill_and_sigstop_cannot_be_blocked() {
        let mut table: ProcessTable<2> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        table.set_signal_mask(init, u64::MAX).unwrap();
        table.signal(init, 15).unwrap();
        table.signal(init, 19).unwrap();
        table.signal(init, 9).unwrap();
        assert_eq!(table.blocking_interrupted(init), Ok(true));
        assert_eq!(table.next_signal(init), Ok(Some(9)));
        assert_eq!(table.next_signal(init), Ok(Some(19)));
        assert_eq!(table.next_signal(init), Ok(None));
    }

    #[test]
    fn fork_inherits_signal_mask_and_dispositions_but_not_pending() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        table.set_signal_mask(init, 1 << (15 - 1)).unwrap();
        table
            .set_signal_action(init, 10, SignalAction::Handler(0x4000))
            .unwrap();
        table
            .set_signal_action(init, 13, SignalAction::Ignore)
            .unwrap();
        table.signal(init, 2).unwrap();
        let child = table.fork(init).unwrap();
        assert_eq!(
            table.signal_action(child, 10),
            Ok(SignalAction::Handler(0x4000))
        );
        assert_eq!(table.signal_action(child, 13), Ok(SignalAction::Ignore));
        assert_eq!(table.blocking_interrupted(child), Ok(false));
        assert_eq!(table.next_signal(child), Ok(None));
        table.signal(child, 15).unwrap();
        assert_eq!(table.next_signal(child), Ok(None));

        // A fork inside a handler leaves the child on the same handler
        // frame, so its sigreturn restores the copied pre-handler mask.
        table.signal(init, 10).unwrap();
        assert_eq!(table.next_signal(init), Ok(Some(2)));
        assert_eq!(
            table.begin_signal(init),
            Ok(Some(SignalDelivery::Handler {
                signal: 10,
                address: 0x4000,
            }))
        );
        let handler_child = table.fork(init).unwrap();
        table.signal(handler_child, 10).unwrap();
        assert_eq!(table.next_signal(handler_child), Ok(None));
        assert_eq!(table.signal_return(handler_child), Ok(()));
        assert_eq!(table.next_signal(handler_child), Ok(Some(10)));
    }

    #[test]
    fn reap_thread_retires_only_exited_non_leader_threads() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let parent = table.fork(init).unwrap();
        let thread = table.clone_thread(parent).unwrap();
        // a running thread is not reapable yet
        assert!(table.reap_thread(thread).is_err());
        // once signaled dead, the non-leader thread retires and its slot empties
        table.signaled(thread, 9).unwrap();
        table.reap_thread(thread).unwrap();
        assert!(table.view(thread).is_err());
        // a process leader is never waitable through reap_thread, even when exited
        table.exit(parent, 0).unwrap();
        assert!(table.reap_thread(parent).is_err());
    }

    #[test]
    fn exec_keeps_pending_signals_and_mask() {
        let mut table: ProcessTable<2> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        table.set_signal_mask(init, 1 << (15 - 1)).unwrap();
        table
            .set_signal_action(init, 10, SignalAction::Handler(0x4000))
            .unwrap();
        table
            .set_signal_action(init, 13, SignalAction::Ignore)
            .unwrap();
        table.signal(init, 15).unwrap();
        table.signal(init, 10).unwrap();
        assert_eq!(table.exec(init), Ok(1));
        assert_eq!(table.signal_action(init, 10), Ok(SignalAction::Default));
        assert_eq!(table.signal_action(init, 13), Ok(SignalAction::Ignore));
        assert_eq!(table.next_signal(init), Ok(Some(10)));
        assert_eq!(table.next_signal(init), Ok(None));
        table.set_signal_mask(init, 0).unwrap();
        assert_eq!(table.next_signal(init), Ok(Some(15)));
    }

    #[test]
    fn exec_inside_handler_keeps_current_mask_and_drops_frame() {
        let mut table: ProcessTable<2> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        table
            .set_signal_action(init, 10, SignalAction::Handler(0x4000))
            .unwrap();
        table.signal(init, 10).unwrap();
        assert_eq!(
            table.begin_signal(init),
            Ok(Some(SignalDelivery::Handler {
                signal: 10,
                address: 0x4000,
            }))
        );
        assert_eq!(table.exec(init), Ok(1));
        assert_eq!(table.signal_return(init), Err(ProcessError::InvalidState));
        table.signal(init, 10).unwrap();
        assert_eq!(table.next_signal(init), Ok(None));
        table.set_signal_mask(init, 0).unwrap();
        assert_eq!(table.next_signal(init), Ok(Some(10)));
    }

    #[test]
    fn exec_group_replaces_leader_and_clears_only_same_tgid_threads() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let leader = table.fork(init).unwrap();
        let caller = table.clone_thread(leader).unwrap();
        let sibling = table.clone_thread(leader).unwrap();
        // a second independent task must survive the group exec
        let bystander = table.fork(init).unwrap();
        let before_b = table.view(bystander).unwrap();
        let (id, epoch) = table.exec_group(caller).unwrap();
        assert_eq!(id.pid, leader.pid);
        assert!(epoch >= 1);
        let after = table.view(id).unwrap();
        assert_eq!(after.state, TaskState::Running);
        assert_eq!(after.exec_epoch, epoch);
        assert_eq!(after.tgid, leader.pid);
        // exec from a non-leader assumes the leader identity and retires the
        // caller's old tid plus every other thread in the same group.
        assert_eq!(table.view(caller), Err(ProcessError::InvalidTask));
        assert_eq!(table.view(sibling), Err(ProcessError::InvalidTask));
        // bystander untouched: still present with same identity
        let after_b = table.view(bystander).unwrap();
        assert_eq!(after_b.id.pid, before_b.id.pid);
        assert_eq!(after_b.tgid, before_b.tgid);
        assert_eq!(table.active(), 3);
    }

    #[test]
    fn futex_remove_task_clears_only_that_tasks_waiters() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let t1 = table.fork(init).unwrap();
        let t2 = table.fork(init).unwrap();
        let mut futex: FutexTable<4> = FutexTable::new();
        futex.wait(t1, 0x2000, 4, 4).unwrap();
        futex.wait(t2, 0x2004, 4, 4).unwrap();
        // removing t2 must clear t2's waiter and nothing else
        futex.remove_task(t2);
        let mut woken = [init; 2];
        assert_eq!(futex.wake(0x2004, 2, &mut woken), Ok(0));
        assert_eq!(futex.wake(0x2000, 2, &mut woken), Ok(1));
        assert_eq!(woken[0], t1);
        // removing t1 clears the last waiter
        futex.remove_task(t1);
        assert_eq!(futex.wake(0x2000, 2, &mut woken), Ok(0));
    }

    #[test]
    fn eventfd_and_futex_have_bounded_linux_style_results() {
        let mut event = EventFd::new(0, false);
        assert_eq!(event.read(), Err(ProcessError::WouldBlock));
        event.write(7).unwrap();
        assert_eq!(event.read(), Ok(7));

        let mut table: ProcessTable<3> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let child = table.fork(init).unwrap();
        let mut futex: FutexTable<2> = FutexTable::new();
        futex.wait(child, 0x1000, 4, 4).unwrap();
        let mut woken = [init; 2];
        assert_eq!(futex.wake(0x1000, 1, &mut woken), Ok(1));
        assert_eq!(woken[0], child);
        assert_eq!(futex.wait(child, 3, 1, 1), Err(ProcessError::InvalidFutex));
    }

    #[test]
    fn exhaustion_invalid_wait_and_shutdown_cleanup_fail_closed() {
        let mut table: ProcessTable<2> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let child = table.fork(init).unwrap();
        assert_eq!(table.fork(init), Err(ProcessError::TableFull));
        assert_eq!(
            table.wait(child, WaitTarget::Specific(init.pid), 0),
            Err(ProcessError::NotChild)
        );
        assert_eq!(table.shutdown(137), 2);
        assert_eq!(table.reap_all(), 2);
        assert_eq!(table.active(), 0);
        assert_eq!(table.view(child), Err(ProcessError::InvalidTask));
    }

    #[test]
    fn views_fills_capacity_and_reports_exact_count() {
        let mut table: ProcessTable<8> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let a = table.fork(init).unwrap();
        let b = table.fork(init).unwrap();
        let filler = TaskView {
            id: init,
            tgid: 0,
            parent: 0,
            process_group: 0,
            session: 0,
            state: TaskState::Running,
            credentials: Credentials::root(),
            exec_epoch: 0,
        };
        let mut out = [filler; 4];
        assert_eq!(table.views(&mut out), 3);
        assert_eq!(out[0].id, init);
        assert_eq!(out[1].id, a);
        assert_eq!(out[2].id, b);
        assert_eq!(out[3].tgid, 0); // beyond count: filler untouched
        let mut small = [filler; 2];
        assert_eq!(table.views(&mut small), 2);
        let mut none: [TaskView; 0] = [];
        assert_eq!(table.views(&mut none), 0);
    }

    #[test]
    fn virtual_clocks_timers_and_epoll_are_deterministic() {
        let mut clock = VirtualClock::new();
        clock.set_realtime_ns(1_000_000).unwrap();
        assert_eq!(clock.advance(100), Ok(100));
        assert_eq!(clock.realtime_ns(), Ok(1_000_100));

        let mut timers: TimerTable<2> = TimerTable::new();
        let timer = timers.create().unwrap();
        timers.arm(timer, clock.monotonic_ns(), 50, 25).unwrap();
        timers.update(clock.advance(125).unwrap());
        assert_eq!(timers.read(timer), Ok(4));
        assert_eq!(timers.read(timer), Err(ProcessError::WouldBlock));
        timers.close(timer).unwrap();

        let mut poll: EventPoll<2> = EventPoll::new();
        poll.add(7, EVENT_READ | EVENT_WRITE).unwrap();
        assert_eq!(poll.ready(7, EVENT_READ), Ok(EVENT_READ));
        assert_eq!(poll.ready(8, EVENT_READ), Err(ProcessError::InvalidEvent));
        poll.remove(7).unwrap();
    }

    #[test]
    fn drop_capabilities_keeps_exactly_the_keep_mask_bits() {
        let mut c = Credentials::root();
        assert_eq!(c.capabilities, u64::MAX);
        c.drop_capabilities(0b0101);
        assert_eq!(c.capabilities, 0b0101);
        c.drop_capabilities(0);
        assert_eq!(c.capabilities, 0);
    }

    #[test]
    fn stdio_aliases_keep_their_origin() {
        let mut pipes: PipeSpace<2, 8, 2> = PipeSpace::new();
        let origin = |pipes: &PipeSpace<2, 8, 2>, task, fd| {
            pipes
                .lookup(task, fd)
                .map(|entry| (entry.kind, entry.origin))
        };
        pipes.duplicate(1, 0, 3, false).unwrap();
        pipes.duplicate(1, 3, 4, true).unwrap();
        pipes.duplicate(1, 1, 5, false).unwrap();
        pipes.duplicate(1, 0, 1, false).unwrap();
        assert_eq!(origin(&pipes, 1, 3), Some((FdKind::External, 0)));
        assert_eq!(origin(&pipes, 1, 4), Some((FdKind::External, 0)));
        assert_eq!(origin(&pipes, 1, 1), Some((FdKind::External, 0)));
        pipes.duplicate(1, 5, 1, false).unwrap();
        assert_eq!(origin(&pipes, 1, 1), Some((FdKind::External, 1)));
        pipes.inherit(2, 1).unwrap();
        assert_eq!(origin(&pipes, 2, 4), Some((FdKind::External, 0)));
        assert_eq!(origin(&pipes, 2, 1), Some((FdKind::External, 1)));
        pipes.create_pipe(1, 6, 7, false).unwrap();
        pipes.duplicate(1, 7, 0, false).unwrap();
        assert_eq!(origin(&pipes, 1, 0), Some((FdKind::PipeWrite, 0)));
    }

    #[test]
    fn set_groups_pins_capacity_and_error_classification() {
        let mut table: ProcessTable<4> = ProcessTable::new();
        let init = table.create_init(Credentials::root()).unwrap();
        let cred = table.credentials_mut(init).unwrap();
        let ok = [7u32; MAX_GROUPS];
        assert!(cred.set_groups(&ok).is_ok());
        assert_eq!(cred.groups().len(), MAX_GROUPS);
        let over = [7u32; MAX_GROUPS + 1];
        assert_eq!(cred.set_groups(&over), Err(ProcessError::GroupLimit));
    }

    #[test]
    fn pipe_release_frees_only_after_last_end() {
        let mut pipes: PipeSpace<2, 8, 2> = PipeSpace::new();
        let id = pipes.create_pipe(1, 6, 7, false).unwrap();
        assert_eq!(pipes.pipe_ends(id), 2);
        assert_eq!(pipes.active_pipes(), 1);
        pipes.duplicate(1, 7, 8, false).unwrap();
        assert_eq!(pipes.pipe_ends(id), 3);
        pipes.close(1, 6).unwrap();
        assert_eq!(pipes.pipe_ends(id), 2);
        assert_eq!(pipes.active_pipes(), 1);
        pipes.close(1, 7).unwrap();
        assert_eq!(pipes.pipe_ends(id), 1);
        assert_eq!(pipes.active_pipes(), 1);
        pipes.close(1, 8).unwrap();
        assert_eq!(pipes.pipe_ends(id), 0);
        assert_eq!(pipes.active_pipes(), 0);
    }

    #[test]
    fn child_status_word_encodes_exit_and_signal() {
        assert_eq!(ChildStatus::Exited(0).word(), 0);
        assert_eq!(ChildStatus::Exited(1).word(), 1 << 8);
        assert_eq!(ChildStatus::Exited(255).word(), 255 << 8);
        // Masking boundaries: & 0xff must truncate out-of-range i32 values
        assert_eq!(ChildStatus::Exited(256).word(), 0);
        assert_eq!(ChildStatus::Exited(-1).word(), 255 << 8);
        assert_eq!(ChildStatus::Signaled(9).word(), 9);
        assert_eq!(ChildStatus::Signaled(127).word(), 127);
        // Masking boundaries: & 0x7f must clear the high bit of u8
        assert_eq!(ChildStatus::Signaled(128).word(), 0);
        assert_eq!(ChildStatus::Signaled(255).word(), 127);
    }

    #[test]
    fn create_pipe_rejects_fd_collisions_and_needs_two_slots() {
        let mut pipes: PipeSpace<2, 4, 2> = PipeSpace::new();
        let id = pipes.create_pipe(1, 0, 1, false).unwrap();
        assert_eq!(pipes.pipe_ends(id), 2);
        // colliding with an existing read or write end
        assert_eq!(
            pipes.create_pipe(1, 0, 2, false),
            Err(ProcessError::InvalidState)
        );
        assert_eq!(
            pipes.create_pipe(1, 2, 1, false),
            Err(ProcessError::InvalidState)
        );
        // one free slot is not enough for a pair: must fail without consuming a pipe
        let mut tight: PipeSpace<2, 3, 2> = PipeSpace::new();
        let a = tight.create_pipe(1, 0, 1, false).unwrap();
        assert_eq!(
            tight.create_pipe(1, 2, 3, false),
            Err(ProcessError::DescriptorFull)
        );
        assert_eq!(tight.pipe_ends(a), 2);
        assert_eq!(tight.active_pipes(), 1);
        // exactly two free slots fit one more pipe
        let id2 = pipes.create_pipe(1, 2, 3, false).unwrap();
        assert_ne!(id, id2);
        assert_eq!(pipes.active_pipes(), 2);
        assert_eq!(
            pipes.create_pipe(1, 4, 5, false),
            Err(ProcessError::DescriptorFull)
        );
    }

    #[test]
    fn exec_scrub_drops_only_cloexec_ends_and_releases_pipes() {
        let mut pipes: PipeSpace<2, 8, 2> = PipeSpace::new();
        let keep = pipes.create_pipe(1, 0, 1, false).unwrap();
        let drop_me = pipes.create_pipe(1, 2, 3, true).unwrap();
        assert_eq!(pipes.active_pipes(), 2);
        // scrub closes both cloexec ends of the second pipe only
        assert_eq!(pipes.exec_scrub(1), 2);
        assert_eq!(pipes.pipe_ends(drop_me), 0);
        assert_eq!(pipes.pipe_ends(keep), 2);
        assert_eq!(pipes.active_pipes(), 1);
        // surviving fds remain usable; scrubbed ones are gone
        assert!(pipes.lookup(1, 0).is_some());
        assert!(pipes.lookup(1, 2).is_none());
        // idempotent: nothing left to scrub
        assert_eq!(pipes.exec_scrub(1), 0);
        // unknown task scrubs nothing
        assert_eq!(pipes.exec_scrub(99), 0);
    }

    #[test]
    fn pipe_ends_reports_zero_for_invalid_and_dead_pipes() {
        let mut pipes: PipeSpace<2, 8, 2> = PipeSpace::new();
        // pipe 0 is always invalid
        assert_eq!(pipes.pipe_ends(0), 0);
        // out-of-range pipe ids: far beyond and exactly one past the table
        assert_eq!(pipes.pipe_ends(99), 0);
        assert_eq!(pipes.pipe_ends(3), 0);
        // create a pipe, verify ends=2
        let id = pipes.create_pipe(1, 6, 7, false).unwrap();
        assert_eq!(pipes.pipe_ends(id), 2);
        // close both ends -> pipe freed, ends report 0
        pipes.close(1, 6).unwrap();
        pipes.close(1, 7).unwrap();
        assert_eq!(pipes.pipe_ends(id), 0);
        // re-create at same slot, verify fresh count
        let id2 = pipes.create_pipe(1, 3, 4, false).unwrap();
        assert_eq!(pipes.pipe_ends(id2), 2);
    }

    #[test]
    fn unshare_copies_shared_table_and_solo_is_noop() {
        let mut pipes: PipeSpace<4, 8, 4> = PipeSpace::new();
        let id = pipes.create_pipe(1, 0, 1, false).unwrap();
        assert_eq!(pipes.pipe_ends(id), 2);
        // solo task: unshare must be a no-op (no extra retain, fds intact)
        pipes.unshare(1).unwrap();
        assert_eq!(pipes.pipe_ends(id), 2);
        assert!(pipes.lookup(1, 0).is_some());
        // share with task 2, then unshare task 1: private copy keeps both ends
        pipes.share(2, 1).unwrap();
        pipes.unshare(1).unwrap();
        assert!(pipes.lookup(1, 0).is_some());
        assert!(pipes.lookup(1, 1).is_some());
        assert_eq!(pipes.pipe_ends(id), 4);
        // task 2 still shares the original table; closing its ends frees only its refs
        pipes.close(2, 0).unwrap();
        pipes.close(2, 1).unwrap();
        assert_eq!(pipes.pipe_ends(id), 2);
        assert!(pipes.lookup(1, 0).is_some());
        // unknown task: Ok, nothing allocated
        pipes.unshare(99).unwrap();
        assert_eq!(pipes.task_fds(99), 0);
    }

    #[test]
    fn event_poll_add_rejects_zero_invalid_and_duplicate() {
        let mut poll: EventPoll<4> = EventPoll::new();
        // descriptor 0 rejected even with valid events
        assert_eq!(poll.add(0, EVENT_READ), Err(ProcessError::InvalidEvent));
        // zero events rejected even with valid descriptor
        assert_eq!(poll.add(5, 0), Err(ProcessError::InvalidEvent));
        // unsupported high bit rejected
        assert_eq!(
            poll.add(5, EVENT_READ | 0x80),
            Err(ProcessError::InvalidEvent)
        );
        // valid single-bit and combined accepted
        poll.add(5, EVENT_READ).unwrap();
        poll.add(6, EVENT_READ | EVENT_WRITE).unwrap();
        // duplicate active descriptor rejected
        assert_eq!(poll.add(5, EVENT_WRITE), Err(ProcessError::InvalidEvent));
        // removed slot can be re-added
        poll.remove(5).unwrap();
        poll.add(5, EVENT_WRITE).unwrap();
    }

    #[test]
    fn timer_update_one_shot_stops_and_periodic_catches_up_exactly() {
        let mut timers: TimerTable<4> = TimerTable::new();
        // one-shot (interval 0): a single expiration, then permanently idle
        let one = timers.create().unwrap();
        timers.arm(one, 0, 10, 0).unwrap();
        timers.update(10);
        assert_eq!(timers.read(one), Ok(1));
        timers.update(1_000);
        assert_eq!(timers.read(one), Err(ProcessError::WouldBlock));
        // periodic: elapsed 100 with deadline 10 / interval 25 => 1 + 3 = 4
        let per = timers.create().unwrap();
        timers.arm(per, 0, 10, 25).unwrap();
        timers.update(100);
        assert_eq!(timers.read(per), Ok(4));
        // no further time passed: nothing new
        timers.update(100);
        assert_eq!(timers.read(per), Err(ProcessError::WouldBlock));
        // before the deadline nothing fires
        let early = timers.create().unwrap();
        timers.arm(early, 100, 50, 0).unwrap();
        timers.update(149);
        assert_eq!(timers.read(early), Err(ProcessError::WouldBlock));
        timers.update(150);
        assert_eq!(timers.read(early), Ok(1));
    }

    #[test]
    fn retain_increments_live_pipe_and_ignores_out_of_range() {
        let mut pipes: PipeSpace<2, 8, 2> = PipeSpace::new();
        let id = pipes.create_pipe(1, 5, 6, false).unwrap();
        let before = pipes.pipe_ends(id);
        pipes.retain(id);
        assert_eq!(pipes.pipe_ends(id), before + 1);
        // out-of-range pipe id must be a safe no-op (guard short-circuits before indexing)
        pipes.retain(3);
        assert_eq!(pipes.pipe_ends(id), before + 1);
    }

    #[test]
    fn set_cloexec_targets_only_the_named_fd() {
        let mut pipes: PipeSpace<2, 8, 2> = PipeSpace::new();
        pipes.duplicate(1, 0, 5, false).unwrap();
        pipes.duplicate(1, 0, 6, false).unwrap();
        pipes.set_cloexec(1, 5, true).unwrap();
        assert!(pipes.lookup(1, 5).unwrap().cloexec);
        assert!(!pipes.lookup(1, 6).unwrap().cloexec);
    }

    #[test]
    fn rename_task_moves_only_the_matching_member() {
        let mut pipes: PipeSpace<2, 8, 2> = PipeSpace::new();
        pipes.duplicate(7, 0, 5, false).unwrap();
        assert!(pipes.lookup(7, 5).is_some());
        pipes.rename_task(7, 9);
        assert!(pipes.lookup(7, 5).is_none());
        assert!(pipes.lookup(9, 5).is_some());
    }
}
