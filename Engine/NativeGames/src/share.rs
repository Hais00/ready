// SPDX-License-Identifier: GPL-3.0-only
//! Memory the game maps: one Mach memory entry per runtime block, sent once to
//! the port it registered, and the placement of standalone buffers in blocks
//! that hold nothing else. The game can write every byte of a published block.
//! In process there is nothing to send: the game uses the runtime's own mapping,
//! and learns where each block lies before the reply that first names it.
use crate::{rt, Result};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::sync::{Mutex, PoisonError};

const POOL_LEN: u64 = 8 << 20;
const POOLED_MAX: u64 = 1 << 20;
/// The runtime rounds a block's length up to this.
const BLOCK_GRAIN: u64 = 64 << 10;
/// Every pooled range starts and ends on this, so free ranges do too.
const SMALL_ALIGN: u64 = 256;
const LARGE_ALIGN: u64 = 16 << 10;
const NEAR_FITS: usize = 8;

mod mach {
    pub type Port = u32;
    pub type Status = i32;

    pub const SEND_MSG: i32 = 0x1;
    pub const SEND_TIMEOUT: i32 = 0x10;
    pub const SEND_TIMED_OUT: Status = 0x1000_0004;
    pub const SEND_INTERRUPTED: Status = 0x1000_0007;
    pub const BITS_COMPLEX: u32 = 0x8000_0000;
    pub const COPY_SEND: u8 = 19;
    pub const PORT_DESCRIPTOR: u8 = 0;
    pub const PROT_READ_WRITE: i32 = 3;
    pub const MAP_MEM_VM_SHARE: i32 = 0x40_0000;

    #[repr(C)]
    #[derive(Default)]
    pub struct Header {
        pub bits: u32,
        pub size: u32,
        pub remote: Port,
        pub local: Port,
        pub voucher: Port,
        pub id: i32,
    }

    #[repr(C)]
    #[derive(Default)]
    pub struct PortDescriptor {
        pub name: Port,
        pub pad1: u32,
        pub pad2: u16,
        pub disposition: u8,
        pub kind: u8,
    }

    /// `RNSBlock` on the wire.
    #[repr(C)]
    #[derive(Default)]
    pub struct Block {
        pub header: Header,
        pub descriptors: u32,
        pub entry: PortDescriptor,
        pub nonce: u64,
        pub id: u64,
        pub length: u64,
    }
    const _: () = assert!(std::mem::size_of::<Block>() == 64);

    extern "C" {
        pub static bootstrap_port: Port;
        pub static mach_task_self_: Port;
        pub static vm_page_size: usize;
        pub fn bootstrap_look_up(bootstrap: Port, name: *const u8, port: *mut Port) -> Status;
        pub fn mach_make_memory_entry_64(
            task: Port,
            size: *mut u64,
            address: u64,
            permission: i32,
            entry: *mut Port,
            parent: Port,
        ) -> Status;
        pub fn mach_msg(
            message: *mut Header,
            option: i32,
            send_size: u32,
            receive_size: u32,
            receive_name: Port,
            timeout_ms: u32,
            notify: Port,
        ) -> Status;
        pub fn mach_msg_destroy(message: *mut Header);
        pub fn mach_port_deallocate(task: Port, name: Port) -> Status;
    }
}

fn release(port: mach::Port) {
    // SAFETY: drops one send right this module owns.
    unsafe { mach::mach_port_deallocate(mach::mach_task_self_, port) };
}

/// A memory entry covering exactly the given pages, however many separate
/// mappings they are made of. The caller owns the send right.
fn entry(address: usize, length: u64) -> Option<mach::Port> {
    let mut size = length;
    let mut port = 0;
    // SAFETY: the kernel validates the range; nothing is read or written here.
    let status = unsafe {
        mach::mach_make_memory_entry_64(
            mach::mach_task_self_,
            &mut size,
            address as u64,
            mach::PROT_READ_WRITE | mach::MAP_MEM_VM_SHARE,
            &mut port,
            0,
        )
    };
    if status != 0 {
        return None;
    }
    if size < length {
        release(port);
        return None;
    }
    Some(port)
}

/// Tells the game of this process a block's number, address and length.
type Announce = Box<dyn Fn(u64, usize, u64) + Send>;

enum Link {
    Port(PortLink),
    Here(Announce),
}

impl Link {
    fn publish(&self, id: u64, address: usize, length: u64) -> bool {
        match self {
            Self::Here(announce) => {
                announce(id, address, length);
                true
            }
            Self::Port(link) => {
                let Some(entry) = entry(address, length) else {
                    return false;
                };
                let sent = link.post(entry, id, length);
                release(entry);
                sent
            }
        }
    }
}

/// The send right to the port the game registered.
struct PortLink {
    port: mach::Port,
    nonce: u64,
}

impl PortLink {
    fn look_up(name: &[u8], nonce: u64) -> Option<Self> {
        let mut service = [0u8; 128];
        if name.is_empty() || name.len() >= service.len() || !name.iter().all(u8::is_ascii_graphic)
        {
            return None;
        }
        service[..name.len()].copy_from_slice(name);
        let mut port = 0;
        // SAFETY: `service` is a NUL-terminated name_t.
        let status =
            unsafe { mach::bootstrap_look_up(mach::bootstrap_port, service.as_ptr(), &mut port) };
        (status == 0 && port != 0 && port != !0).then_some(Self { port, nonce })
    }

    /// Queue one block message. The entry right stays with the caller.
    fn post(&self, entry: mach::Port, id: u64, length: u64) -> bool {
        let mut message = mach::Block {
            header: mach::Header {
                bits: mach::BITS_COMPLEX | u32::from(mach::COPY_SEND),
                size: std::mem::size_of::<mach::Block>() as u32,
                remote: self.port,
                ..Default::default()
            },
            descriptors: 1,
            entry: mach::PortDescriptor {
                name: entry,
                disposition: mach::COPY_SEND,
                kind: mach::PORT_DESCRIPTOR,
                ..Default::default()
            },
            nonce: self.nonce,
            id,
            length,
        };
        // SAFETY: a complete complex message of the stated size; send only.
        let status = unsafe {
            mach::mach_msg(
                &mut message.header,
                mach::SEND_MSG | mach::SEND_TIMEOUT,
                message.header.size,
                0,
                0,
                1000,
                0,
            )
        };
        if status == mach::SEND_TIMED_OUT || status == mach::SEND_INTERRUPTED {
            // The kernel handed the unsent message back, with its own
            // reference to the entry.
            // SAFETY: the returned message is destroyed once and not reused.
            unsafe { mach::mach_msg_destroy(&mut message.header) };
        }
        status == 0
    }
}

impl Drop for PortLink {
    fn drop(&mut self) {
        release(self.port);
    }
}

/// Free ranges of all pool blocks, indexed by place to coalesce and by size to fit.
#[derive(Default)]
pub(crate) struct Ranges {
    places: BTreeMap<(u64, u64), u64>, // (pool, start) -> length
    sizes: BTreeSet<(u64, u64, u64)>,  // (length, pool, start)
}

impl Ranges {
    pub fn insert(&mut self, pool: u64, start: u64, length: u64) {
        self.places.insert((pool, start), length);
        self.sizes.insert((length, pool, start));
    }

    pub fn remove(&mut self, pool: u64, start: u64, length: u64) {
        self.places.remove(&(pool, start));
        self.sizes.remove(&(length, pool, start));
    }

    /// `size` is a multiple of SMALL_ALIGN and `align` is at least that.
    pub fn take(&mut self, size: u64, align: u64) -> Option<(u64, u64)> {
        let fit = |&(length, pool, start): &(u64, u64, u64)| {
            let at = start.next_multiple_of(align);
            (at + size <= start + length).then_some((pool, start, length, at))
        };
        // The tightest ranges may be misaligned. A few are tried, then the
        // first one long enough to fit wherever it starts.
        let (pool, start, length, at) = self
            .sizes
            .range((size, 0, 0)..)
            .take(NEAR_FITS)
            .find_map(fit)
            .or_else(|| {
                let any = size + align - SMALL_ALIGN;
                self.sizes.range((any, 0, 0)..).next().and_then(fit)
            })?;
        self.remove(pool, start, length);
        if at > start {
            self.insert(pool, start, at - start);
        }
        if start + length > at + size {
            self.insert(pool, at + size, start + length - at - size);
        }
        Some((pool, at))
    }

    /// Returns the length of the free range the bytes are now part of.
    pub fn give(&mut self, pool: u64, mut start: u64, mut length: u64) -> u64 {
        if let Some((&(owner, before), &size)) = self.places.range(..(pool, start)).next_back() {
            if owner == pool && before + size == start {
                self.remove(pool, before, size);
                start = before;
                length += size;
            }
        }
        if let Some(&size) = self.places.get(&(pool, start + length)) {
            self.remove(pool, start + length, size);
            length += size;
        }
        self.insert(pool, start, length);
        length
    }
}

/// What this module needs from a runtime block.
pub(crate) trait Region: Clone {
    fn key(&self) -> u64;
    fn host(&self) -> Option<usize>;
    fn size(&self) -> u64;
}

impl Region for rt::Block {
    fn key(&self) -> u64 {
        self.id.get()
    }

    fn host(&self) -> Option<usize> {
        self.contents.map(|p| p.as_ptr() as usize)
    }

    fn size(&self) -> u64 {
        self.len
    }
}

pub(crate) struct Allocation<B = rt::Block> {
    pub block: B,
    pub offset: u64,
    pub share: u64,
    /// Bytes reserved in a pool block; None when the block is this buffer's own.
    pooled: Option<u64>,
}

/// A published block that nothing uses any more. The game is told, and only then
/// the block goes: in process its pages may still be write protected.
pub(crate) struct Gone<B = rt::Block> {
    pub id: u64,
    _block: B,
}

pub(crate) struct Shares<B = rt::Block> {
    budget: u64,
    bytes: u64,
    link: Option<Link>,
    looked_up: bool,
    next: u64,
    published: HashMap<u64, (u64, u64)>, // block -> (share id, length)
    pools: HashMap<u64, B>,
    free: Ranges,
    /// The one wholly free pool block that is kept.
    spare: Option<u64>,
    /// Blocks of buffers that could not be made, still to be announced.
    stray: Vec<Gone<B>>,
}

impl<B: Region> Shares<B> {
    pub fn new(budget: u64) -> Self {
        Self {
            budget,
            bytes: 0,
            link: None,
            looked_up: false,
            next: 1,
            published: HashMap::new(),
            pools: HashMap::new(),
            free: Ranges::default(),
            spare: None,
            stray: Vec::new(),
        }
    }

    /// The game is in this process.
    pub fn connect_here(&mut self, announce: impl Fn(u64, usize, u64) + Send + 'static) {
        self.looked_up = true;
        self.link = Some(Link::Here(Box::new(announce)));
    }

    pub fn connect(&mut self, name: &[u8], nonce: u64) -> bool {
        if self.looked_up {
            return false;
        }
        self.looked_up = true;
        self.link = PortLink::look_up(name, nonce).map(Link::Port);
        self.connected()
    }

    pub fn connected(&self) -> bool {
        self.link.is_some()
    }

    fn fits(&self, length: u64) -> bool {
        self.bytes
            .checked_add(length)
            .is_some_and(|total| total <= self.budget)
    }

    /// The id under which the client can map this block, sending it on first use.
    /// None: no host mapping, over budget, or refused.
    pub fn publish(&mut self, block: &B) -> Option<u64> {
        let link = self.link.as_ref()?;
        if let Some(&(id, _)) = self.published.get(&block.key()) {
            return Some(id);
        }
        let (address, length) = (block.host()?, block.size());
        // SAFETY: set by the system before main and never changed.
        let page = unsafe { mach::vm_page_size };
        if length == 0 || address % page != 0 || length % page as u64 != 0 || !self.fits(length) {
            return None;
        }
        let id = self.next;
        if !link.publish(id, address, length) {
            // A client that stopped receiving would cost a timeout per block.
            self.link = None;
            return None;
        }
        self.next += 1;
        self.bytes += length;
        self.published.insert(block.key(), (id, length));
        Some(id)
    }

    /// Forget a block the consumer is giving up. Pool blocks are only retired
    /// by `free`.
    fn withdraw(&mut self, key: u64) -> Option<u64> {
        if self.pools.contains_key(&key) {
            return None;
        }
        let (id, length) = self.published.remove(&key)?;
        self.bytes -= length;
        Some(id)
    }

    fn allocate_from(
        &mut self,
        length: u64,
        take: impl FnOnce(u64) -> Result<Option<B>>,
    ) -> Result<Option<Allocation<B>>> {
        if !self.connected() || length == 0 {
            return Ok(None);
        }
        if length > POOLED_MAX {
            let Some(rounded) = length.checked_next_multiple_of(BLOCK_GRAIN) else {
                return Ok(None);
            };
            if !self.fits(rounded) {
                return Ok(None);
            }
            let Some(block) = take(length)? else {
                return Ok(None);
            };
            return Ok(self.publish(&block).map(|share| Allocation {
                block,
                offset: 0,
                share,
                pooled: None,
            }));
        }
        let size = length.next_multiple_of(SMALL_ALIGN);
        let align = if size < LARGE_ALIGN {
            SMALL_ALIGN
        } else {
            LARGE_ALIGN
        };
        let place = match self.free.take(size, align) {
            Some(place) => place,
            None => {
                if !self.fits(POOL_LEN) {
                    return Ok(None);
                }
                let Some(block) = take(POOL_LEN)? else {
                    return Ok(None);
                };
                if self.publish(&block).is_none() {
                    return Ok(None);
                }
                let pool = block.key();
                self.pools.insert(pool, block);
                self.free.insert(pool, size, POOL_LEN - size);
                (pool, 0)
            }
        };
        let (pool, offset) = place;
        if self.spare == Some(pool) {
            self.spare = None;
        }
        Ok(Some(Allocation {
            block: self.pools[&pool].clone(),
            offset,
            share: self.published[&pool].0,
            pooled: Some(size),
        }))
    }

    /// Give the range back, after the buffer over it was dropped. Returns its
    /// block, to be announced as UNSHARED, when that is gone too.
    pub fn free(&mut self, allocation: Allocation<B>) -> Option<Gone<B>> {
        let pool = allocation.block.key();
        let Some(size) = allocation.pooled else {
            let id = self.withdraw(pool)?;
            return Some(Gone {
                id,
                _block: allocation.block,
            });
        };
        if self.free.give(pool, allocation.offset, size) < POOL_LEN {
            return None;
        }
        if self.spare.is_none() {
            self.spare = Some(pool);
            return None;
        }
        self.free.remove(pool, 0, POOL_LEN);
        self.pools.remove(&pool);
        let id = self.withdraw(pool)?;
        Some(Gone {
            id,
            _block: allocation.block,
        })
    }

    /// The range of a buffer that could not be made. This may run on a thread
    /// that must not announce anything: `take_stray` answers for the block.
    pub fn undo(&mut self, allocation: Allocation<B>) {
        let gone = self.free(allocation);
        self.stray.extend(gone);
    }

    pub fn take_stray(&mut self) -> Vec<Gone<B>> {
        std::mem::take(&mut self.stray)
    }

    /// Every block still published.
    pub fn published(&self) -> Vec<u64> {
        self.published.values().map(|(id, _)| *id).collect()
    }

    #[cfg(test)]
    pub fn bytes(&self) -> u64 {
        self.bytes
    }
}

impl Shares {
    /// A block is going away. Returns its id if it had been published, to be
    /// announced as UNSHARED.
    pub fn retire(&mut self, block: rt::BlockId) -> Option<u64> {
        self.withdraw(block.get())
    }

    /// Room for one standalone buffer in shared memory. The bytes are whatever
    /// the range last held: the caller zeroes them through its buffer.
    /// None: not connected or over budget, the caller then uses its ordinary
    /// placement. A buffer with a block of its own takes it unlocked, as the
    /// device may need long for it.
    pub fn allocate(
        shares: &Mutex<Self>,
        device: &rt::Device,
        length: u64,
    ) -> Result<Option<Allocation>> {
        let take = |length| match device.take_buffer_block(rt::MemoryClass::Shared, length) {
            Ok(block) => Ok(Some(block)),
            Err(error) if out_of_memory(&error) => Ok(None),
            Err(error) => Err(error.into()),
        };
        let lock = || shares.lock().unwrap_or_else(PoisonError::into_inner);
        if length <= POOLED_MAX {
            return lock().allocate_from(length, take);
        }
        let room = length
            .checked_next_multiple_of(BLOCK_GRAIN)
            .is_some_and(|rounded| lock().fits(rounded));
        if !room {
            return Ok(None);
        }
        let mut block = take(length)?;
        lock().allocate_from(length, |_| Ok(block.take()))
    }
}

pub(crate) fn out_of_memory(error: &rt::Error) -> bool {
    use ash::vk::Result as Vk;
    matches!(
        error,
        rt::Error::Vulkan {
            result: Vk::ERROR_OUT_OF_HOST_MEMORY | Vk::ERROR_OUT_OF_DEVICE_MEMORY,
            ..
        } | rt::Error::Limit(rt::Limit::HostMemory { .. } | rt::Limit::MemoryAllocations { .. })
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::rc::Rc;
    use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};

    const RECEIVE_MSG: i32 = 0x2;
    const RECEIVE_TIMEOUT: i32 = 0x100;
    const MOVE_SEND: u8 = 17;

    extern "C" {
        fn bootstrap_check_in(bootstrap: u32, name: *const u8, port: *mut u32) -> i32;
        fn mach_port_mod_refs(task: u32, name: u32, right: u32, delta: i32) -> i32;
        fn mach_port_get_refs(task: u32, name: u32, right: u32, refs: *mut u32) -> i32;
        fn mach_vm_allocate(task: u32, address: *mut u64, size: u64, flags: i32) -> i32;
        fn mach_vm_deallocate(task: u32, address: u64, size: u64) -> i32;
        fn mach_vm_map(
            task: u32,
            address: *mut u64,
            size: u64,
            mask: u64,
            flags: i32,
            entry: u32,
            offset: u64,
            copy: i32,
            current: i32,
            maximum: i32,
            inheritance: u32,
        ) -> i32;
    }

    fn task() -> u32 {
        unsafe { mach::mach_task_self_ }
    }

    /// Anonymous or entry-backed pages of this process.
    struct Pages {
        address: u64,
        length: u64,
    }

    impl Pages {
        fn new(length: u64) -> Self {
            let mut address = 0;
            assert_eq!(
                unsafe { mach_vm_allocate(task(), &mut address, length, 1) },
                0
            );
            Self { address, length }
        }

        fn map(entry: u32, length: u64) -> Self {
            let mut address = 0;
            let status = unsafe {
                mach_vm_map(
                    task(),
                    &mut address,
                    length,
                    0xffff,
                    1,
                    entry,
                    0,
                    0,
                    3,
                    3,
                    2,
                )
            };
            assert_eq!(status, 0);
            Self { address, length }
        }

        fn word(&self, offset: u64) -> *mut u64 {
            assert!(offset + 8 <= self.length);
            (self.address + offset) as *mut u64
        }

        fn read(&self, offset: u64) -> u64 {
            unsafe { self.word(offset).read_volatile() }
        }

        fn write(&self, offset: u64, value: u64) {
            unsafe { self.word(offset).write_volatile(value) }
        }
    }

    impl Drop for Pages {
        fn drop(&mut self) {
            unsafe { mach_vm_deallocate(task(), self.address, self.length) };
        }
    }

    #[repr(C)]
    #[derive(Default)]
    struct Received {
        block: mach::Block,
        trailer: [u64; 8],
    }

    /// The client end: a registered name and its receive right.
    struct Client {
        name: String,
        port: u32,
    }

    impl Client {
        fn new() -> Self {
            static NEXT: AtomicU32 = AtomicU32::new(0);
            let time = std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos();
            let name = format!(
                "app.ready.native.test.{}.{}.{time:x}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            );
            let service = format!("{name}\0");
            let mut port = 0;
            let status =
                unsafe { bootstrap_check_in(mach::bootstrap_port, service.as_ptr(), &mut port) };
            assert_eq!(status, 0);
            Self { name, port }
        }

        fn receive(&self, nonce: u64, timeout_ms: u32) -> Option<(u64, Pages)> {
            let mut got = Received::default();
            let status = unsafe {
                mach::mach_msg(
                    &mut got.block.header,
                    RECEIVE_MSG | RECEIVE_TIMEOUT,
                    0,
                    std::mem::size_of::<Received>() as u32,
                    self.port,
                    timeout_ms,
                    0,
                )
            };
            if status != 0 {
                return None;
            }
            let m = got.block;
            assert_ne!(m.header.bits & mach::BITS_COMPLEX, 0);
            assert_eq!((m.header.size, m.header.id, m.descriptors), (64, 0, 1));
            assert_eq!(m.entry.disposition, MOVE_SEND);
            assert_eq!(m.entry.kind, mach::PORT_DESCRIPTOR);
            assert_eq!(m.nonce, nonce);
            let pages = Pages::map(m.entry.name, m.length);
            release(m.entry.name);
            Some((m.id, pages))
        }

        fn close(&self) {
            assert_eq!(unsafe { mach_port_mod_refs(task(), self.port, 1, -1) }, 0);
        }
    }

    #[derive(Clone)]
    struct Fake(Rc<FakeBlock>);
    struct FakeBlock {
        key: u64,
        pages: Pages,
        mapped: bool,
    }

    impl Fake {
        fn new(length: u64) -> Self {
            static NEXT: AtomicU64 = AtomicU64::new(1);
            Self(Rc::new(FakeBlock {
                key: NEXT.fetch_add(1, Ordering::Relaxed),
                pages: Pages::new(length.next_multiple_of(BLOCK_GRAIN)),
                mapped: true,
            }))
        }
    }

    impl Region for Fake {
        fn key(&self) -> u64 {
            self.0.key
        }

        fn host(&self) -> Option<usize> {
            self.0.mapped.then_some(self.0.pages.address as usize)
        }

        fn size(&self) -> u64 {
            self.0.pages.length
        }
    }

    fn connected(budget: u64) -> (Client, Shares<Fake>) {
        let client = Client::new();
        let mut shares = Shares::new(budget);
        assert!(shares.connect(client.name.as_bytes(), 7));
        (client, shares)
    }

    /// Allocate, receiving what it sends so that the port never fills.
    fn allocate(
        client: &Client,
        shares: &mut Shares<Fake>,
        length: u64,
    ) -> Option<Allocation<Fake>> {
        let made = shares
            .allocate_from(length, |n| Ok(Some(Fake::new(n))))
            .unwrap();
        while client.receive(7, 0).is_some() {}
        made
    }

    #[test]
    fn publishes_a_block_the_client_maps_and_both_sides_write() {
        let (client, mut shares) = connected(1 << 30);
        let block = Fake::new(3 * BLOCK_GRAIN);
        block.0.pages.write(0, 11);
        let id = shares.publish(&block).unwrap();
        assert_eq!(id, 1);
        assert_eq!(shares.publish(&block), Some(1));
        let (got, view) = client.receive(7, 1000).unwrap();
        assert_eq!((got, view.length), (1, 3 * BLOCK_GRAIN));
        assert!(client.receive(7, 0).is_none(), "sent once");
        assert_eq!(view.read(0), 11);
        view.write(view.length - 8, 22);
        assert_eq!(block.0.pages.read(view.length - 8), 22);
        block.0.pages.write(8, 33);
        assert_eq!(view.read(8), 33);
        assert_eq!(shares.bytes(), 3 * BLOCK_GRAIN);
        assert_eq!(shares.withdraw(block.key()), Some(1));
        assert_eq!(shares.withdraw(block.key()), None);
        assert_eq!(shares.bytes(), 0);
        assert_eq!(shares.publish(&block), Some(2), "ids are not reused");
    }

    #[test]
    fn refuses_unmapped_and_misaligned_blocks() {
        let (client, mut shares) = connected(1 << 30);
        let mut block = Fake::new(BLOCK_GRAIN);
        Rc::get_mut(&mut block.0).unwrap().mapped = false;
        assert_eq!(shares.publish(&block), None);
        let pages = Pages::new(BLOCK_GRAIN);
        for (address, length) in [(8, BLOCK_GRAIN - 16), (0, 8), (0, 0)] {
            let odd = Fake(Rc::new(FakeBlock {
                key: 1 << 40,
                pages: Pages {
                    address: pages.address + address,
                    length,
                },
                mapped: true,
            }));
            assert_eq!(shares.publish(&odd), None);
            // Its pages belong to `pages`.
            std::mem::forget(odd);
        }
        assert!(shares.connected());
        assert_eq!(shares.bytes(), 0);
        assert!(client.receive(7, 0).is_none());
    }

    #[test]
    fn one_entry_covers_a_view_of_many_separate_runs() {
        const RUN: u64 = 64 << 10;
        const RUNS: u64 = 256;
        let source = Pages::new(2 * RUN * RUNS);
        let view = Pages::new(RUN * RUNS);
        for i in 0..RUNS {
            let from = source.address + 2 * (RUNS - 1 - i) * RUN;
            let mut size = RUN;
            let mut piece = 0;
            let mut at = view.address + i * RUN;
            unsafe {
                assert_eq!(
                    mach::mach_make_memory_entry_64(task(), &mut size, from, 3, &mut piece, 0),
                    0
                );
                // VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE
                assert_eq!(
                    mach_vm_map(task(), &mut at, RUN, 0, 0x4000, piece, 0, 0, 3, 3, 2),
                    0
                );
            }
            release(piece);
            source.write(2 * (RUNS - 1 - i) * RUN, i + 1);
        }
        let client = Client::new();
        let link = PortLink::look_up(client.name.as_bytes(), 9).unwrap();
        let port = entry(view.address as usize, view.length).unwrap();
        assert!(link.post(port, 5, view.length));
        release(port);
        let (id, mapped) = client.receive(9, 1000).unwrap();
        assert_eq!(id, 5);
        for i in 0..RUNS {
            assert_eq!(mapped.read(i * RUN), i + 1);
            mapped.write(i * RUN + 8, 3 * i);
            assert_eq!(source.read(2 * (RUNS - 1 - i) * RUN + 8), 3 * i);
        }
    }

    #[test]
    fn connect_rejects_bad_and_unknown_names_and_tries_once() {
        let client = Client::new();
        let long = vec![b'a'; 128];
        for name in [&b""[..], b"a b", b"a\0b", b"\xc3\xa9", &long] {
            assert!(PortLink::look_up(name, 1).is_none());
        }
        let mut shares = Shares::<Fake>::new(1 << 30);
        assert!(!shares.connect(b"app.ready.native.test.unknown", 1));
        assert!(!shares.connect(client.name.as_bytes(), 1));
        assert!(!shares.connected());
        assert_eq!(shares.publish(&Fake::new(BLOCK_GRAIN)), None);
        assert!(allocate(&client, &mut shares, 256).is_none());
    }

    #[test]
    fn a_closed_port_breaks_the_connection() {
        let (client, mut shares) = connected(1 << 30);
        let held = allocate(&client, &mut shares, 256).unwrap();
        client.close();
        assert_eq!(shares.publish(&Fake::new(BLOCK_GRAIN)), None);
        assert!(!shares.connected());
        assert!(allocate(&client, &mut shares, 256).is_none());
        assert!(!shares.connect(client.name.as_bytes(), 7));
        assert_eq!(shares.bytes(), POOL_LEN);
        assert!(shares.free(held).is_none());
    }

    #[test]
    fn a_full_port_times_out_without_leaking_the_entry() {
        let client = Client::new();
        let link = PortLink::look_up(client.name.as_bytes(), 1).unwrap();
        let pages = Pages::new(BLOCK_GRAIN);
        let port = entry(pages.address as usize, pages.length).unwrap();
        // The default queue holds five messages.
        let mut queued = 0;
        while link.post(port, queued + 1, pages.length) {
            queued += 1;
            assert!(queued < 2000);
        }
        let mut refs = 0;
        // The queued messages hold the entry themselves: ours is the only name.
        assert_eq!(unsafe { mach_port_get_refs(task(), port, 0, &mut refs) }, 0);
        assert_eq!(refs, 1);
        for id in 1..=queued {
            assert_eq!(client.receive(1, 1000).unwrap().0, id);
        }
        release(port);
    }

    #[test]
    fn budget_refusals_leave_nothing_behind() {
        let (client, mut shares) = connected(POOL_LEN + 2 * BLOCK_GRAIN);
        assert_eq!(shares.publish(&Fake::new(2 * POOL_LEN)), None);
        assert!(allocate(&client, &mut shares, 2 * POOL_LEN).is_none());
        assert!(allocate(&client, &mut shares, u64::MAX).is_none());
        assert_eq!((shares.bytes(), shares.next), (0, 1));
        let first = allocate(&client, &mut shares, POOLED_MAX).unwrap();
        assert_eq!(shares.bytes(), POOL_LEN);
        assert!(allocate(&client, &mut shares, POOLED_MAX + 1).is_none());
        let mut held = vec![first];
        while let Some(more) = allocate(&client, &mut shares, POOLED_MAX) {
            held.push(more);
        }
        assert_eq!(held.len() as u64, POOL_LEN / POOLED_MAX);
        assert_eq!((shares.bytes(), shares.pools.len()), (POOL_LEN, 1));
        let block = Fake::new(2 * BLOCK_GRAIN);
        assert!(shares.publish(&block).is_some());
        assert_eq!(shares.publish(&Fake::new(BLOCK_GRAIN)), None);
        // A declined or failed take charges nothing and uses no id.
        let (_other, mut fresh) = connected(1 << 30);
        for length in [256, POOLED_MAX + 1] {
            let declined = fresh.allocate_from(length, |_| Ok(None));
            assert!(declined.unwrap().is_none());
            assert!(fresh.allocate_from(length, |_| Err("lost".into())).is_err());
        }
        assert_eq!((fresh.bytes(), fresh.next, fresh.pools.len()), (0, 1, 0));
        assert!(fresh.free.places.is_empty());
    }

    #[test]
    fn keeps_one_empty_pool_and_retires_the_others() {
        let (client, mut shares) = connected(1 << 30);
        let per_pool = POOL_LEN / POOLED_MAX;
        let held: Vec<_> = (0..3 * per_pool)
            .map(|_| allocate(&client, &mut shares, POOLED_MAX).unwrap())
            .collect();
        assert_eq!(shares.pools.len(), 3);
        let ids: BTreeSet<u64> = held.iter().map(|a| a.share).collect();
        let retired: Vec<u64> = held
            .into_iter()
            .filter_map(|a| shares.free(a))
            .map(|gone| gone.id)
            .collect();
        assert_eq!(retired.len(), 2);
        assert!(retired.iter().all(|id| ids.contains(id)));
        assert_eq!((shares.pools.len(), shares.bytes()), (1, POOL_LEN));
        let again = allocate(&client, &mut shares, 100).unwrap();
        assert!(ids.contains(&again.share) && !retired.contains(&again.share));
        assert_eq!(shares.spare, None);
        let pool = again.block.key();
        assert_eq!(
            shares.withdraw(pool),
            None,
            "pool blocks are not the caller's"
        );
        assert!(shares.free(again).is_none());
        assert_eq!(shares.spare, Some(pool));
    }

    #[test]
    fn large_buffers_own_their_block() {
        let (client, mut shares) = connected(1 << 30);
        let small = allocate(&client, &mut shares, 20_000).unwrap();
        let large = allocate(&client, &mut shares, POOLED_MAX + 1).unwrap();
        assert_eq!((small.offset, large.offset), (0, 0));
        assert_ne!(small.share, large.share);
        assert_ne!(small.block.key(), large.block.key());
        let (share, length) = (large.share, large.block.size());
        assert_eq!(shares.bytes(), POOL_LEN + length);
        assert_eq!(shares.free(large).map(|gone| gone.id), Some(share));
        assert_eq!(shares.bytes(), POOL_LEN);
    }

    #[test]
    fn a_game_of_this_process_learns_each_block_once_before_its_reply() {
        let told = std::sync::Arc::new(Mutex::new(Vec::new()));
        let heard = told.clone();
        let mut shares = Shares::<Fake>::new(1 << 30);
        shares.connect_here(move |id, address, length| {
            heard.lock().unwrap().push((id, address, length));
        });
        assert!(shares.connected() && !shares.connect(b"app.ready.other", 1));
        let make = |shares: &mut Shares<Fake>, length| {
            shares
                .allocate_from(length, |n| Ok(Some(Fake::new(n))))
                .unwrap()
                .unwrap()
        };
        let small = make(&mut shares, 300);
        let other = make(&mut shares, 300);
        let large = make(&mut shares, POOLED_MAX + 1);
        let place = |a: &Allocation<Fake>| (a.share, a.block.host().unwrap(), a.block.size());
        assert_eq!(*told.lock().unwrap(), [place(&small), place(&large)]);
        assert_eq!((other.share, other.offset), (small.share, 512));
        // A buffer that could not be made: its block is announced later, and is
        // still there when it is.
        let (id, block) = (large.share, std::rc::Rc::downgrade(&large.block.0));
        shares.undo(large);
        shares.undo(other);
        let stray = shares.take_stray();
        assert_eq!(stray.iter().map(|gone| gone.id).collect::<Vec<_>>(), [id]);
        assert!(block.upgrade().is_some());
        drop(stray);
        assert!(block.upgrade().is_none() && shares.take_stray().is_empty());
        assert_eq!(shares.published(), [small.share]);
    }

    #[test]
    fn allocator_matches_a_reference_model() {
        const POOLS: u64 = 4;
        let mut seed = 0x9e37_79b9_7f4a_7c15u64;
        let mut random = move |below: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % below
        };
        let mut ranges = Ranges::default();
        for pool in 0..POOLS {
            ranges.insert(pool, 0, POOL_LEN);
        }
        let mut live = BTreeMap::<(u64, u64), u64>::new();
        let mut order = Vec::new();
        let mut refused = 0;
        for step in 0..50_000 {
            if order.is_empty() || random(100) < 55 {
                let length = match random(10) {
                    0 => 1 + random(POOLED_MAX),
                    1 | 2 => 1 + random(8 * LARGE_ALIGN),
                    _ => 1 + random(2048),
                };
                let size = length.next_multiple_of(SMALL_ALIGN);
                let align = if size < LARGE_ALIGN {
                    SMALL_ALIGN
                } else {
                    LARGE_ALIGN
                };
                match ranges.take(size, align) {
                    Some((pool, at)) => {
                        assert_eq!(at % align, 0);
                        assert!(at + size <= POOL_LEN);
                        if let Some((&(p, start), &n)) = live.range(..(pool, at + size)).next_back()
                        {
                            assert!(p != pool || start + n <= at, "overlap at step {step}");
                        }
                        assert!(live.insert((pool, at), size).is_none());
                        order.push((pool, at));
                    }
                    None => {
                        // A range with this much room fits at any start.
                        let enough = size + align - SMALL_ALIGN;
                        assert!(ranges.places.values().all(|&n| n < enough));
                        refused += 1;
                    }
                }
            } else {
                let key = order.swap_remove(random(order.len() as u64) as usize);
                let size = live.remove(&key).unwrap();
                ranges.give(key.0, key.1, size);
            }
            if step % 97 == 0 || step == 49_999 {
                // The free ranges are exactly the gaps between live ones.
                let mut gaps = BTreeMap::new();
                for pool in 0..POOLS {
                    let mut end = 0;
                    for (&(_, start), &n) in live.range((pool, 0)..(pool + 1, 0)) {
                        if start > end {
                            gaps.insert((pool, end), start - end);
                        }
                        end = start + n;
                    }
                    if end < POOL_LEN {
                        gaps.insert((pool, end), POOL_LEN - end);
                    }
                }
                assert_eq!(ranges.places, gaps, "step {step}");
                assert_eq!(ranges.sizes.len(), gaps.len());
            }
        }
        assert!(refused > 0, "the pools never filled");
        for (key, size) in live {
            ranges.give(key.0, key.1, size);
        }
        assert_eq!(ranges.places.len() as u64, POOLS);
        assert!(ranges.places.values().all(|&n| n == POOL_LEN));
    }

    #[test]
    #[ignore = "requires a locally built Ready.app for the Apple Vulkan driver"]
    fn shares_runtime_blocks_of_the_apple_gpu() -> Result<()> {
        use ash::vk;
        use std::os::unix::ffi::OsStrExt;
        let dir = std::path::PathBuf::from(
            std::env::var_os("READY_TEST_APPLE_APP").ok_or("missing test bundle")?,
        )
        .join("Contents/Frameworks");
        let target = std::ffi::CString::new(
            dir.join("libvulkan_kosmickrisp.dylib")
                .as_os_str()
                .as_bytes(),
        )?;
        // SAFETY: the bundle's own driver, mapped until the test process ends.
        let instance = unsafe {
            let handle = libc::dlopen(target.as_ptr(), libc::RTLD_LOCAL | libc::RTLD_NOW);
            if handle.is_null() {
                return Err("Apple Vulkan ICD unavailable".into());
            }
            let symbol = libc::dlsym(handle, c"vk_icdGetInstanceProcAddr".as_ptr());
            if symbol.is_null() {
                return Err("missing Apple Vulkan ICD entry".into());
            }
            let get: vk::PFN_vkGetInstanceProcAddr = std::mem::transmute(symbol);
            rt::Instance::with_drivers(Some(&dir.join("libvulkan.1.dylib")), &[], &[get])?
        };
        let physical = instance
            .physical_devices()?
            .into_iter()
            .find(|p| {
                let props = unsafe { instance.raw().1.get_physical_device_properties(p.raw()) };
                props.vendor_id == 0x106b
            })
            .ok_or("an Apple GPU is required")?;
        let device = rt::Device::new(&physical, crate::output::options(0, &physical)?)?;
        let client = Client::new();
        let shares: Mutex<Shares> = Mutex::new(Shares::new(1 << 30));
        assert!(shares.lock().unwrap().connect(client.name.as_bytes(), 3));
        let mut views = HashMap::new();
        for length in [100, 40_000, 3 << 20] {
            let held = Shares::allocate(&shares, &device, length)?.ok_or("not placed")?;
            // Small ones share the first pool block, which is sent once.
            if !views.contains_key(&held.share) {
                let (id, view) = client.receive(3, 1000).ok_or("nothing sent")?;
                views.insert(id, view);
            }
            let view = &views[&held.share];
            let buffer = device.new_buffer(held.block.id, held.offset, length, Some(0))?;
            let at = buffer.contents().ok_or("unmapped")?.as_ptr().cast::<u64>();
            assert_eq!(view.read(held.offset), 0);
            unsafe { at.write_volatile(length) };
            assert_eq!(view.read(held.offset), length);
            view.write(held.offset, !length);
            assert_eq!(unsafe { at.read_volatile() }, !length);
            drop(buffer);
            shares.lock().unwrap().free(held);
        }
        let mut shares = shares.into_inner().unwrap();
        assert_eq!(views.len(), 2);
        assert_eq!(shares.bytes(), POOL_LEN);
        let block = device.take_block(rt::MemoryClass::Shared, 4 << 20)?;
        let id = shares.publish(&block).ok_or("heap block not published")?;
        assert_eq!(client.receive(3, 1000).ok_or("nothing sent")?.0, id);
        assert_eq!(shares.retire(block.id), Some(id));
        drop(block);
        assert!(device.quiesce(std::time::Duration::from_secs(10)));
        Ok(())
    }
}
