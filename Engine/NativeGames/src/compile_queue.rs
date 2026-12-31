// SPDX-License-Identifier: GPL-3.0-only
//! Threads for work that must not delay the request loop. A job is answered
//! exactly once, whether it runs, panics or is abandoned.
use std::collections::VecDeque;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, PoisonError};
use std::thread::JoinHandle;

/// Compiling uses every core it gets; the game needs the others.
const THREADS: usize = 4;
/// A driver's compiler runs on the calling thread, however deep it goes.
const STACK: usize = 8 << 20;
/// Bounds on what waits. Past them the caller runs the job itself.
const QUEUED: usize = 1024;
const QUEUED_BYTES: usize = 128 << 20;

pub(crate) struct Job {
    run: Box<dyn FnOnce(Option<&str>) + Send>,
    /// What the job holds while it waits.
    bytes: usize,
}

impl Job {
    /// `done` receives the outcome of `work`: its own, or why it never finished.
    pub fn new<T: 'static>(
        bytes: usize,
        work: impl FnOnce() -> Result<T, String> + Send + 'static,
        done: impl FnOnce(Result<T, String>) + Send + 'static,
    ) -> Self {
        let run = move |refused: Option<&str>| {
            done(match refused {
                Some(reason) => Err(reason.into()),
                None => catch_unwind(AssertUnwindSafe(work))
                    .unwrap_or_else(|_| Err("internal compilation failure".into())),
            })
        };
        Self {
            run: Box::new(run),
            bytes,
        }
    }

    /// Answers without running, once no thread takes jobs any more.
    pub fn abandon(self) {
        self.finish(Some("the Metal renderer is closing"));
    }

    fn finish(self, refused: Option<&str>) {
        // A thread of the pool outlives whatever one job does.
        let _ = catch_unwind(AssertUnwindSafe(|| (self.run)(refused)));
    }
}

#[derive(Default)]
struct Queue {
    jobs: VecDeque<Job>,
    bytes: usize,
    closing: bool,
}

#[derive(Default)]
struct Shared {
    queue: Mutex<Queue>,
    queued: Condvar,
}

impl Shared {
    fn lock(&self) -> MutexGuard<'_, Queue> {
        self.queue.lock().unwrap_or_else(PoisonError::into_inner)
    }
}

/// Jobs start in the order they arrive and end in any order. Threads start with
/// the first job. Dropping the pool lets running jobs end and abandons the rest.
pub(crate) struct Pool {
    shared: Arc<Shared>,
    workers: Vec<JoinHandle<()>>,
    threads: usize,
}

impl Default for Pool {
    fn default() -> Self {
        let cores = std::thread::available_parallelism().map_or(2, |n| n.get());
        Self::new(THREADS.min(cores.saturating_sub(1)).max(1))
    }
}

impl Pool {
    pub fn new(threads: usize) -> Self {
        Self {
            shared: Arc::default(),
            workers: Vec::new(),
            threads,
        }
    }

    /// Without a thread or room the job runs here, so it is never lost.
    pub fn submit(&mut self, job: Job) {
        while self.workers.len() < self.threads {
            let shared = self.shared.clone();
            let worker = std::thread::Builder::new()
                .name("ready-compile".into())
                .stack_size(STACK)
                .spawn(move || work(&shared));
            match worker {
                Ok(worker) => self.workers.push(worker),
                Err(_) => break,
            }
        }
        let mut queue = self.shared.lock();
        if self.workers.is_empty()
            || queue.jobs.len() >= QUEUED
            || queue.bytes + job.bytes > QUEUED_BYTES
        {
            drop(queue);
            return job.finish(None);
        }
        queue.bytes += job.bytes;
        queue.jobs.push_back(job);
        drop(queue);
        self.shared.queued.notify_one();
    }
}

impl Drop for Pool {
    fn drop(&mut self) {
        let abandoned = {
            let mut queue = self.shared.lock();
            queue.closing = true;
            queue.bytes = 0;
            std::mem::take(&mut queue.jobs)
        };
        self.shared.queued.notify_all();
        for job in abandoned {
            job.abandon();
        }
        for worker in self.workers.drain(..) {
            let _ = worker.join();
        }
    }
}

fn work(shared: &Shared) {
    // Below the submit and completion threads of the runtime, which are user
    // initiated at priority 0. Utility would starve a game waiting for this.
    #[cfg(target_os = "macos")]
    // SAFETY: it sets a property of the calling thread alone.
    unsafe {
        libc::pthread_set_qos_class_self_np(libc::qos_class_t::QOS_CLASS_USER_INITIATED, -8);
    }
    loop {
        let job = {
            let mut queue = shared.lock();
            while queue.jobs.is_empty() && !queue.closing {
                queue = (shared.queued.wait(queue)).unwrap_or_else(PoisonError::into_inner);
            }
            let Some(job) = queue.jobs.pop_front() else {
                return;
            };
            queue.bytes -= job.bytes;
            job
        };
        job.finish(None);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc::{channel, Receiver, Sender};
    use std::time::Duration;

    type Outcome = (u32, Result<u32, String>);

    fn job(
        id: u32,
        out: &Sender<Outcome>,
        work: impl FnOnce() -> Result<u32, String> + Send + 'static,
    ) -> Job {
        let out = out.clone();
        Job::new(1, work, move |result| out.send((id, result)).unwrap())
    }
    fn next(outcomes: &Receiver<Outcome>) -> Outcome {
        outcomes.recv_timeout(Duration::from_secs(10)).unwrap()
    }
    fn held(out: &Sender<Outcome>, id: u32) -> (Job, Sender<()>, Receiver<()>) {
        let (open, gate) = channel::<()>();
        let (started, running) = channel();
        let held = job(id, out, move || {
            started.send(()).unwrap();
            let _ = gate.recv_timeout(Duration::from_secs(10));
            Ok(id)
        });
        (held, open, running)
    }

    #[test]
    fn a_slow_job_holds_no_other_back() {
        let (out, outcomes) = channel();
        let mut pool = Pool::new(2);
        let (slow, open, _running) = held(&out, 1);
        pool.submit(slow);
        for id in 2..=20 {
            pool.submit(job(id, &out, move || Ok(id)));
        }
        for id in 2..=20 {
            assert_eq!(next(&outcomes), (id, Ok(id)));
        }
        open.send(()).unwrap();
        assert_eq!(next(&outcomes), (1, Ok(1)));
    }

    #[test]
    fn failures_and_panics_are_answered_and_cost_no_thread() {
        let (out, outcomes) = channel();
        let mut pool = Pool::new(1);
        pool.submit(job(1, &out, || Err("refused".into())));
        pool.submit(job(2, &out, || panic!("planned panic of a test")));
        pool.submit(job(3, &out, || Ok(3)));
        assert_eq!(next(&outcomes), (1, Err("refused".into())));
        assert_eq!(
            next(&outcomes),
            (2, Err("internal compilation failure".into()))
        );
        assert_eq!(next(&outcomes), (3, Ok(3)));
    }

    #[test]
    fn closing_finishes_the_running_job_and_fails_the_queued_ones() {
        let (out, outcomes) = channel();
        let mut pool = Pool::new(1);
        let (first, open, running) = held(&out, 1);
        pool.submit(first);
        running.recv_timeout(Duration::from_secs(10)).unwrap();
        for id in 2..=5 {
            pool.submit(job(id, &out, move || Ok(id)));
        }
        let closer = std::thread::spawn(move || drop(pool));
        // The abandoned ones are answered while the first still runs.
        for id in 2..=5 {
            assert_eq!(
                next(&outcomes),
                (id, Err("the Metal renderer is closing".into()))
            );
        }
        open.send(()).unwrap();
        assert_eq!(next(&outcomes), (1, Ok(1)));
        closer.join().unwrap();
        assert!(outcomes.try_recv().is_err());
    }

    #[test]
    fn what_cannot_wait_runs_on_the_caller() {
        let (out, outcomes) = channel();
        let mut none = Pool::new(0);
        none.submit(job(1, &out, || Ok(1)));
        assert_eq!(outcomes.try_recv().unwrap(), (1, Ok(1)));
        let mut pool = Pool::new(1);
        let mut large = job(2, &out, || Ok(2));
        large.bytes = QUEUED_BYTES + 1;
        pool.submit(large);
        assert_eq!(outcomes.try_recv().unwrap(), (2, Ok(2)));
    }
}
