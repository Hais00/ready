// SPDX-License-Identifier: GPL-3.0-only
//! Asynchronous PyroWave presentation (op 65). The request thread names a
//! drawable and goes on; one thread submits its encode once the rendering it
//! reads is on the queue, another waits for it and hands the packet to the game.
use super::*;
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, PoisonError};
use std::thread::JoinHandle;

/// The encoder's slots (ReadyNativeOutput.cpp): tickets accepted and not yet
/// answered never exceed them, so submit always finds one free.
const SLOTS: usize = 3;

/// Runs a call with the runtime's queue lock held.
type QueueLock = Box<dyn Fn(&mut dyn FnMut()) + Send>;

/// The encoder's callbacks as the two threads hold them.
#[derive(Clone, Copy)]
struct Encoder(output::Callbacks);

// SAFETY: one thread calls submit and one calls collect, as the callbacks are
// made for, and the owner keeps their context until the presenter is dropped.
unsafe impl Send for Encoder {}

/// A drawable to encode.
struct Drawable {
    image: vk::Image,
    layout: vk::ImageLayout,
    width: u32,
    height: u32,
    /// Answers once the rendering before it has passed vkQueueSubmit2; closed
    /// without an answer when it never will.
    submitted: Receiver<()>,
    encode: Encode,
}

/// What an encode on the GPU still needs.
struct Encode {
    /// The texture: the runtime does not know the encode reads it.
    keep: Box<dyn Send>,
    /// Whether that rendering succeeded. Asked once the encode is done.
    rendered: Box<dyn FnOnce() -> bool + Send>,
}

#[derive(Default)]
struct Flight {
    count: Mutex<usize>,
    landed: Condvar,
}

impl Flight {
    fn count(&self) -> MutexGuard<'_, usize> {
        self.count.lock().unwrap_or_else(PoisonError::into_inner)
    }

    fn wait_below(&self, limit: usize) -> MutexGuard<'_, usize> {
        let mut count = self.count();
        while *count >= limit {
            count = (self.landed.wait(count)).unwrap_or_else(PoisonError::into_inner);
        }
        count
    }
}

/// One accepted ticket. It is answered once, at the latest when dropped.
struct Ticket {
    number: u64,
    /// Profile time of the request, and the tickets in flight ahead of it.
    received: u64,
    ahead: usize,
    sink: events::Sink,
    flight: Arc<Flight>,
    answered: bool,
}

impl Ticket {
    fn packet(mut self, gpu_ns: u64, bytes: &[u8]) {
        self.answered = true;
        self.sink.packet(self.number, gpu_ns, bytes);
    }

    fn fail(mut self, reason: &str) {
        self.answered = true;
        self.sink.present_failed(self.number, reason);
    }
}

impl Drop for Ticket {
    fn drop(&mut self) {
        if !self.answered {
            self.sink
                .present_failed(self.number, "presentation abandoned");
        }
        // After the event: a drained presenter has queued every outcome.
        *self.flight.count() -= 1;
        self.flight.landed.notify_all();
    }
}

type Job = (Ticket, std::result::Result<Drawable, String>);
/// The slot of a submitted encode and when it was submitted.
type Submitted = (Ticket, std::result::Result<(u32, u64, Encode), String>);

/// The two threads, apart from the device that names their drawables.
struct Pipeline {
    sink: events::Sink,
    flight: Arc<Flight>,
    jobs: Option<Sender<Job>>,
    threads: Vec<JoinHandle<()>>,
}

impl Pipeline {
    fn start(lock: QueueLock, encoder: Encoder, sink: events::Sink) -> std::io::Result<Self> {
        let (jobs, accepted) = mpsc::channel::<Job>();
        let (submitted, encoding) = mpsc::channel::<Submitted>();
        let mut pipeline = Self {
            sink,
            flight: Arc::default(),
            jobs: Some(jobs),
            threads: Vec::with_capacity(2),
        };
        // A failed spawn closes the channels, and dropping the pipeline joins
        // the thread already running.
        pipeline.threads.push(
            std::thread::Builder::new()
                .name("ready-present-submit".into())
                .spawn(move || submit(&lock, encoder, accepted, submitted))?,
        );
        pipeline.threads.push(
            std::thread::Builder::new()
                .name("ready-present-collect".into())
                .spawn(move || collect(encoder, encoding))?,
        );
        Ok(pipeline)
    }

    /// Takes a place for ticket `number`, waiting while all slots are taken.
    fn accept(&self, number: u64, received: u64) -> Ticket {
        let mut count = self.flight.wait_below(SLOTS);
        let ahead = *count;
        *count += 1;
        drop(count);
        Ticket {
            number,
            received,
            ahead,
            sink: self.sink.clone(),
            flight: Arc::clone(&self.flight),
            answered: false,
        }
    }

    /// Failures travel with the encodes, so outcomes keep ticket order.
    fn push(&self, ticket: Ticket, drawable: std::result::Result<Drawable, String>) {
        if let Some(jobs) = &self.jobs {
            // A refused job is dropped, which answers its ticket.
            let _ = jobs.send((ticket, drawable));
        }
    }

    fn drain(&self) {
        drop(self.flight.wait_below(1));
    }
}

impl Drop for Pipeline {
    fn drop(&mut self) {
        // Each thread ends once the channel feeding it is closed and empty.
        self.jobs = None;
        for thread in self.threads.drain(..) {
            let _ = thread.join();
        }
    }
}

fn submit(lock: &QueueLock, encoder: Encoder, jobs: Receiver<Job>, done: Sender<Submitted>) {
    for (ticket, drawable) in jobs {
        let encode = drawable.and_then(|drawable| {
            drawable
                .submitted
                .recv()
                .map_err(|_| "the rendering before the drawable was not submitted".to_string())?;
            let mut slot = 0;
            let mut accepted = false;
            // SAFETY: the image lives while its texture is kept, and the lock
            // gives the callback the queue alone.
            lock(&mut || unsafe {
                accepted = (encoder.0.submit)(
                    encoder.0.context,
                    drawable.image,
                    drawable.layout,
                    drawable.width,
                    drawable.height,
                    &mut slot,
                );
            });
            if !accepted {
                return Err("the encoder refused the drawable".to_string());
            }
            let now = profile::now();
            profile::record(
                25,
                ticket.received,
                now,
                ticket.number,
                ticket.ahead as u64,
                0,
                0,
            );
            Ok((slot, now, drawable.encode))
        });
        if done.send((ticket, encode)).is_err() {
            return;
        }
    }
}

fn collect(encoder: Encoder, encodes: Receiver<Submitted>) {
    for (ticket, encode) in encodes {
        let (slot, submitted, encode) = match encode {
            Ok(encode) => encode,
            Err(reason) => {
                ticket.fail(&reason);
                continue;
            }
        };
        let (take, context) = (encoder.0.collect, encoder.0.context);
        let mut bytes = std::ptr::null();
        let mut length = 0;
        let mut gpu_ns = 0;
        // SAFETY: a submitted slot, collected only here. The first call waits
        // for the fence alone, the second takes the packet and frees the slot.
        let waited = unsafe {
            take(
                context,
                slot,
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                std::ptr::null_mut(),
            )
        };
        let fence = profile::now();
        let taken = waited && unsafe { take(context, slot, &mut bytes, &mut length, &mut gpu_ns) };
        // SAFETY: the packet is the slot's until this thread collects it again.
        let packet = (taken && !bytes.is_null() && (8..=16 << 20).contains(&length))
            .then(|| unsafe { std::slice::from_raw_parts(bytes, length) });
        profile::record(26, submitted, fence, ticket.number, gpu_ns, 0, 0);
        let rendered = (encode.rendered)();
        // Before the game learns of the packet and may release the drawable.
        drop(encode.keep);
        match packet {
            _ if !rendered => ticket.fail("the rendering of the drawable failed"),
            None => ticket.fail("the encode failed"),
            Some(packet) => {
                ticket.sink.wait_for_room(SLOTS);
                let number = ticket.number;
                let length = packet.len() as u64;
                ticket.packet(gpu_ns, packet);
                profile::record(27, fence, profile::now(), number, length, 0, 0);
            }
        }
    }
}

pub(crate) struct Presenter {
    queue: rt::CommandQueue,
    /// Signalled by each marker, only to give it work.
    order: rt::Event,
    markers: u64,
    mode: u32,
    pipeline: Pipeline,
}

impl Presenter {
    pub fn start(
        device: &rt::Device,
        queue: &rt::CommandQueue,
        callbacks: output::Callbacks,
        sink: events::Sink,
    ) -> Result<Self> {
        let locked = device.clone();
        let lock: QueueLock = Box::new(move |call| locked.with_present_queue(|_| call()));
        Ok(Self {
            queue: queue.clone(),
            order: device.new_event()?,
            markers: 0,
            mode: callbacks.mode,
            pipeline: Pipeline::start(lock, Encoder(callbacks), sink)?,
        })
    }

    /// Op 65. Validates and queues. `after` is the last command buffer committed
    /// before it. Blocks only while all slots are taken, which is the
    /// back-pressure.
    pub fn present(
        &mut self,
        texture: &rt::Texture,
        width: u64,
        height: u64,
        ticket: u64,
        after: Option<rt::CommandBuffer>,
    ) {
        let ticket = self.pipeline.accept(ticket, profile::now());
        let drawable = self
            .drawable(texture, width, height, after)
            .map_err(|error| error.to_string());
        self.pipeline.push(ticket, drawable);
    }

    /// Wait until every accepted ticket was delivered.
    pub fn drain(&mut self) {
        self.pipeline.drain();
    }

    fn drawable(
        &mut self,
        texture: &rt::Texture,
        width: u64,
        height: u64,
        after: Option<rt::CommandBuffer>,
    ) -> Result<Drawable> {
        if self.mode != 2 {
            return Err("output not available".into());
        }
        let (image, layout) = output::drawable(texture, width, height, self.mode)?;
        let desc = texture.descriptor();
        Ok(Drawable {
            image,
            layout,
            width: desc.width,
            height: desc.height,
            submitted: self.mark()?,
            encode: Encode {
                keep: Box::new(texture.clone()),
                rendered: Box::new(move || {
                    after.is_none_or(|commands| {
                        commands.wait_until_completed().is_ok() && commands.error().is_none()
                    })
                }),
            },
        })
    }

    /// The encode is our own Vulkan on the runtime's one queue: it reads what was
    /// submitted before it, while commit only hands work to the runtime's submit
    /// thread. wait_until_scheduled returns for a command buffer still held in a
    /// group or for room, send_now only asks, and a committed command buffer takes
    /// no submitted handler. So one of ours follows on the same queue: its handler
    /// runs after it, and all the queue's work before it, passed vkQueueSubmit2.
    /// The event signal gives it work, so it has a submission, which also takes
    /// uploads still waiting for one.
    fn mark(&mut self) -> Result<Receiver<()>> {
        let marker = self.queue.untimed_command_buffer()?;
        self.markers += 1;
        marker.encode_signal_event(&self.order, self.markers)?;
        let (told, submitted) = mpsc::channel();
        marker.add_submitted_handler(move |_| {
            let _ = told.send(());
        })?;
        marker.commit()?;
        self.queue.send_now(&marker);
        Ok(submitted)
    }
}

#[cfg(all(test, target_os = "macos"))]
mod tests {
    use super::*;
    use crate::events::tests::read_record;
    use ash::vk::Handle;
    use std::ffi::c_void;
    use std::os::unix::net::UnixStream;
    use std::time::Duration;

    const PACKET: u32 = 3;
    const FAILED: u32 = 4;
    const REFUSED: u64 = 1000;
    const LOST: u64 = 2000;

    /// An encoder whose "image" is a number: its packet repeats it, and its
    /// fence takes `number % 3` steps of 5 ms once the gate is open.
    #[derive(Default)]
    struct Fake {
        state: Mutex<State>,
        opened: Condvar,
    }

    #[derive(Default)]
    struct State {
        closed: bool,
        slots: [Option<u64>; SLOTS],
        most: usize,
        order: Vec<u64>,
        packets: [Vec<u8>; SLOTS],
    }

    unsafe extern "C" fn fake_submit(
        context: *mut c_void,
        image: vk::Image,
        _: vk::ImageLayout,
        _: u32,
        _: u32,
        slot: *mut u32,
    ) -> bool {
        let fake = unsafe { &*context.cast::<Fake>() };
        let mut state = fake.state.lock().unwrap();
        if image.as_raw() == REFUSED {
            return false;
        }
        let Some(free) = state.slots.iter().position(Option::is_none) else {
            return false;
        };
        state.slots[free] = Some(image.as_raw());
        state.order.push(image.as_raw());
        let busy = state.slots.iter().flatten().count();
        state.most = state.most.max(busy);
        unsafe { *slot = free as u32 };
        true
    }

    unsafe extern "C" fn fake_collect(
        context: *mut c_void,
        slot: u32,
        bytes: *mut *const u8,
        size: *mut usize,
        gpu_ns: *mut u64,
    ) -> bool {
        let fake = unsafe { &*context.cast::<Fake>() };
        let slot = slot as usize;
        let mut state = fake.state.lock().unwrap();
        let number = state.slots[slot].expect("a submitted slot");
        if bytes.is_null() {
            while state.closed {
                state = fake.opened.wait(state).unwrap();
            }
            drop(state);
            std::thread::sleep(Duration::from_millis(5 * (number % 3)));
            if number == LOST {
                fake.state.lock().unwrap().slots[slot] = None;
                return false;
            }
            return true;
        }
        state.packets[slot] = vec![number as u8; 16];
        state.slots[slot] = None;
        unsafe {
            *bytes = state.packets[slot].as_ptr();
            *size = 16;
            *gpu_ns = number;
        }
        true
    }

    struct Bench {
        pipeline: Option<Pipeline>,
        fake: Arc<Fake>,
        events: Option<events::Events>,
        game: UnixStream,
    }

    fn bench() -> Bench {
        let (ours, game) = UnixStream::pair().unwrap();
        game.set_read_timeout(Some(Duration::from_secs(10)))
            .unwrap();
        let events = events::Events::over(ours);
        let fake = Arc::new(Fake::default());
        let mut callbacks = output::Callbacks::test_framebuffer();
        callbacks.context = Arc::as_ptr(&fake).cast_mut().cast();
        callbacks.submit = fake_submit;
        callbacks.collect = fake_collect;
        let queue = Mutex::new(());
        let lock: QueueLock = Box::new(move |call| {
            let _held = queue.lock().unwrap();
            call();
        });
        Bench {
            pipeline: Some(Pipeline::start(lock, Encoder(callbacks), events.sink()).unwrap()),
            fake,
            events: Some(events),
            game,
        }
    }

    fn drawable(number: u64) -> (Sender<()>, Drawable) {
        let (told, submitted) = mpsc::channel();
        let drawable = Drawable {
            image: vk::Image::from_raw(number),
            layout: vk::ImageLayout::GENERAL,
            width: 128,
            height: 128,
            submitted,
            encode: Encode {
                keep: Box::new(()),
                rendered: Box::new(|| true),
            },
        };
        (told, drawable)
    }

    /// A drawable whose rendering is already submitted.
    fn present(pipeline: &Pipeline, ticket: u64, number: u64) {
        let (told, drawable) = drawable(number);
        told.send(()).unwrap();
        pipeline.push(pipeline.accept(ticket, 0), Ok(drawable));
    }

    impl Bench {
        fn pipeline(&self) -> &Pipeline {
            self.pipeline.as_ref().unwrap()
        }

        fn close(&self, closed: bool) {
            self.fake.state.lock().unwrap().closed = closed;
            self.fake.opened.notify_all();
        }

        fn expect_packet(&mut self, ticket: u64, number: u64) {
            let record = read_record(&mut self.game).unwrap();
            assert_eq!(record, (PACKET, ticket, number, 0, vec![number as u8; 16]));
        }

        fn expect_failure(&mut self, ticket: u64, expected: &str) {
            let (kind, serial, .., reason) = read_record(&mut self.game).unwrap();
            assert_eq!((kind, serial), (FAILED, ticket));
            assert_eq!(String::from_utf8(reason).unwrap(), expected);
        }

        /// The presenter goes first, then the stream it writes to.
        fn finish(&mut self) {
            self.pipeline = None;
            self.events = None;
            assert_eq!(read_record(&mut self.game), None);
        }
    }

    #[test]
    fn packets_come_in_ticket_order() {
        let mut bench = bench();
        for ticket in 1..=12 {
            present(bench.pipeline(), ticket, ticket);
        }
        for ticket in 1..=12 {
            bench.expect_packet(ticket, ticket);
        }
        assert_eq!(
            bench.fake.state.lock().unwrap().order,
            (1..=12).collect::<Vec<_>>()
        );
        bench.finish();
    }

    #[test]
    fn a_fourth_ticket_waits_for_a_slot() {
        let mut bench = bench();
        bench.close(true);
        for ticket in 1..=3 {
            present(bench.pipeline(), ticket, ticket);
        }
        let pipeline = bench.pipeline.take().unwrap();
        let (returned, fourth) = mpsc::channel();
        let thread = std::thread::spawn(move || {
            present(&pipeline, 4, 4);
            returned.send(()).unwrap();
            pipeline
        });
        assert!(fourth.recv_timeout(Duration::from_millis(100)).is_err());
        bench.close(false);
        fourth.recv_timeout(Duration::from_secs(10)).unwrap();
        bench.pipeline = Some(thread.join().unwrap());
        for ticket in 1..=4 {
            bench.expect_packet(ticket, ticket);
        }
        assert_eq!(bench.fake.state.lock().unwrap().most, SLOTS);
        bench.finish();
    }

    #[test]
    fn a_failed_ticket_keeps_the_others_in_place() {
        let mut bench = bench();
        let pipeline = bench.pipeline.take().unwrap();
        let thread = std::thread::spawn(move || {
            present(&pipeline, 1, 1);
            pipeline.push(pipeline.accept(2, 0), Err("drawable size mismatch".into()));
            present(&pipeline, 3, REFUSED);
            present(&pipeline, 4, LOST);
            let (told, unsubmitted) = drawable(5);
            drop(told);
            pipeline.push(pipeline.accept(5, 0), Ok(unsubmitted));
            let (told, mut broken) = drawable(6);
            told.send(()).unwrap();
            broken.encode.rendered = Box::new(|| false);
            pipeline.push(pipeline.accept(6, 0), Ok(broken));
            present(&pipeline, 7, 7);
            pipeline
        });
        bench.expect_packet(1, 1);
        bench.expect_failure(2, "drawable size mismatch");
        bench.expect_failure(3, "the encoder refused the drawable");
        bench.expect_failure(4, "the encode failed");
        bench.expect_failure(5, "the rendering before the drawable was not submitted");
        bench.expect_failure(6, "the rendering of the drawable failed");
        bench.expect_packet(7, 7);
        bench.pipeline = Some(thread.join().unwrap());
        assert_eq!(bench.fake.state.lock().unwrap().slots, [None; SLOTS]);
        bench.finish();
    }

    #[test]
    fn an_abandoned_ticket_is_still_answered() {
        let mut bench = bench();
        drop(bench.pipeline().accept(1, 0));
        bench.expect_failure(1, "presentation abandoned");
        bench.pipeline().drain();
        bench.finish();
    }

    #[test]
    fn encodes_wait_for_their_rendering() {
        let mut bench = bench();
        let (told, first) = drawable(1);
        bench
            .pipeline()
            .push(bench.pipeline().accept(1, 0), Ok(first));
        present(bench.pipeline(), 2, 2);
        std::thread::sleep(Duration::from_millis(50));
        assert!(bench.fake.state.lock().unwrap().order.is_empty());
        told.send(()).unwrap();
        bench.expect_packet(1, 1);
        bench.expect_packet(2, 2);
        assert_eq!(bench.fake.state.lock().unwrap().order, [1, 2]);
        bench.finish();
    }

    #[test]
    fn drain_returns_once_everything_is_answered() {
        let mut bench = bench();
        bench.close(true);
        for ticket in 1..=3 {
            present(bench.pipeline(), ticket, ticket);
        }
        let fake = Arc::clone(&bench.fake);
        let opener = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(50));
            fake.state.lock().unwrap().closed = false;
            fake.opened.notify_all();
        });
        bench.pipeline().drain();
        assert_eq!(*bench.pipeline().flight.count(), 0);
        assert_eq!(bench.fake.state.lock().unwrap().slots, [None; SLOTS]);
        opener.join().unwrap();
        for ticket in 1..=3 {
            bench.expect_packet(ticket, ticket);
        }
        bench.finish();
    }

    #[test]
    fn dropping_finishes_the_pending_work() {
        let mut bench = bench();
        for ticket in 1..=3 {
            present(bench.pipeline(), ticket, ticket);
        }
        bench.pipeline = None;
        assert_eq!(bench.fake.state.lock().unwrap().slots, [None; SLOTS]);
        for ticket in 1..=3 {
            bench.expect_packet(ticket, ticket);
        }
        bench.finish();
    }
}
