// SPDX-License-Identifier: GPL-2.0-or-later
//! Device, index-pool, resource wrappers, and command-buffer lifetime tracking
//! bridging the C ABI to the rewritten `metal2vulkan-runtime`.

use metal2vulkan::library::{
    Function, FunctionConstantValues, FunctionStage, Library,
};
use metal2vulkan::metal::{PixelFormat, TextureUsage};
use metal2vulkan::pipeline::{FunctionDescriptor, LinkedFunction, NumberedSampler};
use metal2vulkan_runtime::{
    Block, Buffer, CommandBuffer, CommandQueue, ComputePipelineState, Device, Error,
    IndexClass, Instance, RenderPipelineState, SamplerState, SharedEvent, Texture,
    TileRenderPipelineState, YCbCrMatrix, YCbCrRange,
};
use std::collections::{BTreeSet, HashMap, VecDeque};
use std::path::PathBuf;
use std::ptr::NonNull;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex, OnceLock, PoisonError, Weak};
use std::thread::JoinHandle;
use std::time::Duration;

fn lock<T>(m: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    m.lock().unwrap_or_else(PoisonError::into_inner)
}

/// Generation-gated free-list for Set 1 bindless indices (`IndexClass::Texture` / `Sampler`).
/// Released indices are quarantined until all command buffers alive at the time of release
/// have completed (or been dropped uncommitted), preventing any in-flight descriptor displacement.
struct IndexPool {
    next: u32,
    end: u32,
    quarantine: VecDeque<(u32, u64)>,
}

impl IndexPool {
    fn new(first: u32, count: u32) -> Self {
        Self {
            next: first,
            end: first + count,
            quarantine: VecDeque::new(),
        }
    }

    fn alloc(&mut self, safe_gen: u64) -> Option<u32> {
        if let Some(&(idx, gen)) = self.quarantine.front() {
            if gen <= safe_gen {
                self.quarantine.pop_front();
                return Some(idx);
            }
        }
        if self.next < self.end {
            let idx = self.next;
            self.next += 1;
            return Some(idx);
        }
        None
    }

    fn alloc_after_idle(&mut self) -> Option<u32> {
        self.quarantine.pop_front().map(|(idx, _)| idx)
    }

    fn release(&mut self, idx: u32, current_gen: u64) {
        self.quarantine.push_back((idx, current_gen));
    }
}

/// Tracks active (created or in-flight) command buffer generations.
struct CbTracker {
    next_gen: u64,
    live: BTreeSet<u64>,
}

impl CbTracker {
    fn new() -> Self {
        Self {
            next_gen: 0,
            live: BTreeSet::new(),
        }
    }

    fn begin(&mut self) -> u64 {
        self.next_gen += 1;
        let g = self.next_gen;
        self.live.insert(g);
        g
    }

    fn finish(&mut self, g: u64) {
        self.live.remove(&g);
    }

    fn current_gen(&self) -> u64 {
        self.next_gen
    }

    fn safe_gen(&self) -> u64 {
        match self.live.first() {
            Some(&oldest) => oldest.saturating_sub(1),
            None => self.next_gen,
        }
    }
}

/// Minimal zero-dependency SHA-256 for reflection cache keys.
pub struct Sha256 {
    h: [u32; 8],
    buf: [u8; 64],
    buf_len: usize,
    total_bits: u64,
}

impl Sha256 {
    pub fn new() -> Self {
        Self {
            h: [
                0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
            ],
            buf: [0; 64],
            buf_len: 0,
            total_bits: 0,
        }
    }

    fn compress(h: &mut [u32; 8], block: &[u8; 64]) {
        const K: [u32; 64] = [
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
        ];
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([
                block[i * 4],
                block[i * 4 + 1],
                block[i * 4 + 2],
                block[i * 4 + 3],
            ]);
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
        }
        let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh] = *h;
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = hh.wrapping_add(s1).wrapping_add(ch).wrapping_add(K[i]).wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g;
            g = f;
            f = e;
            e = d.wrapping_add(t1);
            d = c;
            c = b;
            b = a;
            a = t1.wrapping_add(t2);
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
        h[5] = h[5].wrapping_add(f);
        h[6] = h[6].wrapping_add(g);
        h[7] = h[7].wrapping_add(hh);
    }

    pub fn update(&mut self, mut data: &[u8]) {
        self.total_bits = self.total_bits.wrapping_add((data.len() as u64) * 8);
        if self.buf_len > 0 {
            let take = (64 - self.buf_len).min(data.len());
            self.buf[self.buf_len..self.buf_len + take].copy_from_slice(&data[..take]);
            self.buf_len += take;
            data = &data[take..];
            if self.buf_len == 64 {
                let blk = self.buf;
                Self::compress(&mut self.h, &blk);
                self.buf_len = 0;
            }
        }
        while data.len() >= 64 {
            let blk: [u8; 64] = data[..64].try_into().unwrap();
            Self::compress(&mut self.h, &blk);
            data = &data[64..];
        }
        if !data.is_empty() {
            self.buf[..data.len()].copy_from_slice(data);
            self.buf_len = data.len();
        }
    }

    pub fn update_u32(&mut self, v: u32) {
        self.update(&v.to_le_bytes());
    }

    pub fn update_u64(&mut self, v: u64) {
        self.update(&v.to_le_bytes());
    }

    pub fn update_str(&mut self, s: &str) {
        self.update_u32(s.len() as u32);
        self.update(s.as_bytes());
    }

    pub fn finalize(mut self) -> [u8; 32] {
        let bits = self.total_bits;
        self.buf[self.buf_len] = 0x80;
        self.buf_len += 1;
        if self.buf_len > 56 {
            self.buf[self.buf_len..64].fill(0);
            let blk = self.buf;
            Self::compress(&mut self.h, &blk);
            self.buf_len = 0;
        }
        self.buf[self.buf_len..56].fill(0);
        self.buf[56..64].copy_from_slice(&bits.to_be_bytes());
        let blk = self.buf;
        Self::compress(&mut self.h, &blk);
        let mut out = [0u8; 32];
        for (i, word) in self.h.iter().enumerate() {
            out[i * 4..i * 4 + 4].copy_from_slice(&word.to_be_bytes());
        }
        out
    }
}

enum FinishJob {
    Compute(Weak<ComputePipelineState>),
    Render(Weak<RenderPipelineState>),
    Tile(Weak<TileRenderPipelineState>),
}

struct FinishQueue {
    jobs: VecDeque<FinishJob>,
    stop: bool,
}

/// Background thread pool for `finish_pipeline()` so `vkCreate*Pipelines` RPCs overlap in parallel
/// instead of blocking the caller synchronously on every pipeline creation.
pub struct FinishPool {
    sync_mode: bool,
    state: Arc<(Mutex<FinishQueue>, Condvar)>,
    workers: Mutex<Vec<JoinHandle<()>>>,
}

impl FinishPool {
    fn new() -> Self {
        let sync_mode = std::env::var_os("XNU_CPU_METAL_SYNC_FINISH").is_some();
        Self {
            sync_mode,
            state: Arc::new((
                Mutex::new(FinishQueue {
                    jobs: VecDeque::new(),
                    stop: false,
                }),
                Condvar::new(),
            )),
            workers: Mutex::new(Vec::new()),
        }
    }

    fn ensure_started(&self) {
        let mut workers = lock(&self.workers);
        if !workers.is_empty() {
            return;
        }
        let n = std::thread::available_parallelism()
            .map(|p| p.get().clamp(2, 4))
            .unwrap_or(4);
        for i in 0..n {
            let st = Arc::clone(&self.state);
            if let Ok(h) = std::thread::Builder::new()
                .name(format!("m2v-finish-{i}"))
                .spawn(move || {
                    let (ref mtx, ref cv) = *st;
                    loop {
                        let job = {
                            let mut q = lock(mtx);
                            while q.jobs.is_empty() && !q.stop {
                                q = cv.wait(q).unwrap_or_else(PoisonError::into_inner);
                            }
                            if q.stop && q.jobs.is_empty() {
                                break;
                            }
                            q.jobs.pop_front()
                        };
                        match job {
                            Some(FinishJob::Compute(w)) => {
                                if let Some(pso) = w.upgrade() {
                                    let _ = pso.finish_pipeline();
                                }
                            }
                            Some(FinishJob::Render(w)) => {
                                if let Some(pso) = w.upgrade() {
                                    let _ = pso.finish_pipeline();
                                }
                            }
                            Some(FinishJob::Tile(w)) => {
                                if let Some(pso) = w.upgrade() {
                                    let _ = pso.finish_pipeline();
                                }
                            }
                            None => {}
                        }
                    }
                })
            {
                workers.push(h);
            }
        }
    }

    pub fn submit_compute(&self, pso: &Arc<ComputePipelineState>) {
        if self.sync_mode {
            let _ = pso.finish_pipeline();
            return;
        }
        self.ensure_started();
        let (ref mtx, ref cv) = *self.state;
        lock(mtx).jobs.push_back(FinishJob::Compute(Arc::downgrade(pso)));
        cv.notify_one();
    }

    pub fn submit_render(&self, pso: &Arc<RenderPipelineState>) {
        if self.sync_mode {
            let _ = pso.finish_pipeline();
            return;
        }
        self.ensure_started();
        let (ref mtx, ref cv) = *self.state;
        lock(mtx).jobs.push_back(FinishJob::Render(Arc::downgrade(pso)));
        cv.notify_one();
    }

    pub fn submit_tile(&self, pso: &Arc<TileRenderPipelineState>) {
        if self.sync_mode {
            let _ = pso.finish_pipeline();
            return;
        }
        self.ensure_started();
        let (ref mtx, ref cv) = *self.state;
        lock(mtx).jobs.push_back(FinishJob::Tile(Arc::downgrade(pso)));
        cv.notify_one();
    }
}

impl Drop for FinishPool {
    fn drop(&mut self) {
        let (ref mtx, ref cv) = *self.state;
        {
            let mut q = lock(mtx);
            q.stop = true;
            q.jobs.clear();
        }
        cv.notify_all();
        let handles: Vec<JoinHandle<()>> = std::mem::take(&mut *lock(&self.workers));
        for h in handles {
            let _ = h.join();
        }
    }
}

/// The LC_UUID of this library (the bridge with metal2vulkan linked in), which the linker derives
/// from its contents: a reflection cached by another build of either is never answered.
fn image_uuid() -> [u8; 16] {
    static UUID: OnceLock<[u8; 16]> = OnceLock::new();
    *UUID.get_or_init(|| {
        // A data address (a function's would carry a pointer signature on arm64e).
        let addr = &UUID as *const OnceLock<[u8; 16]> as *const libc::c_void;
        // SAFETY: dladdr fills `info` for an address inside a loaded image; the header and load
        // commands it points at are mapped for the image's lifetime, and each read stays inside
        // the command sizes the header states.
        unsafe {
            let mut info: libc::Dl_info = std::mem::zeroed();
            if libc::dladdr(addr, &mut info) == 0 || info.dli_fbase.is_null() {
                return [0; 16];
            }
            let base = info.dli_fbase as *const u8;
            if (base as *const u32).read_unaligned() != 0xfeed_facf {
                return [0; 16];
            }
            let ncmds = (base.add(16) as *const u32).read_unaligned();
            let mut at = base.add(32);
            for _ in 0..ncmds {
                let cmd = (at as *const u32).read_unaligned();
                let size = (at.add(4) as *const u32).read_unaligned() as usize;
                if cmd == 0x1b {
                    // LC_UUID
                    let mut uuid = [0u8; 16];
                    std::ptr::copy_nonoverlapping(at.add(8), uuid.as_mut_ptr(), 16);
                    return uuid;
                }
                if size < 8 {
                    break;
                }
                at = at.add(size);
            }
            [0; 16]
        }
    })
}

/// In-memory + on-disk cache for serialized pipeline reflection JSON, avoiding redundant AIR
/// bitcode decoding on warm launches. Keys take this library's build (`image_uuid`); the plugin
/// bounds the directory (`xcmPruneCaches`, which a hit's renewed time keeps an entry from).
pub struct ReflCache {
    dir: Option<PathBuf>,
    mem: Mutex<HashMap<[u8; 32], String>>,
}

impl ReflCache {
    fn new(cache_dir: Option<PathBuf>) -> Self {
        let disabled = std::env::var_os("XNU_CPU_METAL_NO_REFL_CACHE").is_some();
        let dir = if disabled {
            None
        } else {
            cache_dir.map(|d| d.join("refl"))
        };
        Self {
            dir,
            mem: Mutex::new(HashMap::new()),
        }
    }

    fn key_hex(key: &[u8; 32]) -> String {
        const HEX: &[u8; 16] = b"0123456789abcdef";
        let mut s = String::with_capacity(64);
        for &b in key {
            s.push(HEX[(b >> 4) as usize] as char);
            s.push(HEX[(b & 0xf) as usize] as char);
        }
        s
    }

    pub fn get_or_compute(
        &self,
        key: [u8; 32],
        compute: impl FnOnce() -> Option<String>,
    ) -> Option<String> {
        let key = {
            let mut sha = Sha256::new();
            sha.update(&image_uuid());
            sha.update(&key);
            sha.finalize()
        };
        if let Some(hit) = lock(&self.mem).get(&key).cloned() {
            return Some(hit);
        }
        let disk_path = self.dir.as_ref().map(|root| {
            let hex = Self::key_hex(&key);
            root.join(&hex[..2]).join(format!("{hex}.json"))
        });
        if let Some(ref path) = disk_path {
            if let Ok(text) = std::fs::read_to_string(path) {
                if text.starts_with('{') && text.ends_with('}') {
                    if let Ok(f) = std::fs::File::options().append(true).open(path) {
                        let _ = f.set_modified(std::time::SystemTime::now());
                    }
                    let mut m = lock(&self.mem);
                    if m.len() >= 2048 {
                        m.clear();
                    }
                    m.insert(key, text.clone());
                    return Some(text);
                }
            }
        }
        let val = compute()?;
        {
            let mut m = lock(&self.mem);
            if m.len() >= 2048 {
                m.clear();
            }
            m.insert(key, val.clone());
        }
        if let Some(ref path) = disk_path {
            if let Some(parent) = path.parent() {
                let _ = std::fs::create_dir_all(parent);
                let tmp = path.with_extension(format!(
                    "tmp.{}.{:?}",
                    std::process::id(),
                    std::thread::current().id()
                ));
                if std::fs::write(&tmp, val.as_bytes()).is_ok() {
                    if std::fs::rename(&tmp, path).is_err() {
                        let _ = std::fs::remove_file(&tmp);
                    }
                } else {
                    let _ = std::fs::remove_file(&tmp);
                }
            }
        }
        Some(val)
    }
}

/// Shared state for an open Vulkan/Metal device.
/// Field drop order matters: `finish_pool` -> `readback_queue` -> `device` -> `_instance`.
pub struct DeviceInner {
    pub finish_pool: FinishPool,
    pub refl_cache: ReflCache,
    pub readback_queue: OnceLock<CommandQueue>,
    pub device: Device,
    pub _instance: Instance,
    pub name: String,
    pub max_workgroup_size: [u64; 3],
    tex_pool: Mutex<IndexPool>,
    samp_pool: Mutex<IndexPool>,
    constexpr_samplers: Mutex<HashMap<[u64; 2], u32>>,
    cb_tracker: Mutex<CbTracker>,
}

impl DeviceInner {
    pub fn new(
        instance: Instance,
        device: Device,
        name: String,
        max_workgroup_size: [u64; 3],
        cache_dir: Option<PathBuf>,
    ) -> Result<Arc<Self>, Error> {
        let tex_range = IndexClass::Texture.range();
        let samp_range = IndexClass::Sampler.range();
        let tex_grant = device.grant_indices(
            IndexClass::Texture,
            tex_range.start,
            tex_range.end - tex_range.start,
        )?;
        let samp_grant = device.grant_indices(
            IndexClass::Sampler,
            samp_range.start,
            samp_range.end - samp_range.start,
        )?;
        Ok(Arc::new(Self {
            finish_pool: FinishPool::new(),
            refl_cache: ReflCache::new(cache_dir),
            readback_queue: OnceLock::new(),
            device,
            _instance: instance,
            name,
            max_workgroup_size,
            tex_pool: Mutex::new(IndexPool::new(tex_grant.first, tex_grant.count)),
            samp_pool: Mutex::new(IndexPool::new(samp_grant.first, samp_grant.count)),
            constexpr_samplers: Mutex::new(HashMap::new()),
            cb_tracker: Mutex::new(CbTracker::new()),
        }))
    }

    pub fn begin_cb(&self) -> u64 {
        lock(&self.cb_tracker).begin()
    }

    pub fn finish_cb(&self, gen: u64) {
        lock(&self.cb_tracker).finish(gen);
    }

    fn current_gen(&self) -> u64 {
        lock(&self.cb_tracker).current_gen()
    }

    fn safe_gen(&self) -> u64 {
        lock(&self.cb_tracker).safe_gen()
    }

    pub fn alloc_texture_index(&self) -> Result<u32, String> {
        let safe = self.safe_gen();
        if let Some(idx) = lock(&self.tex_pool).alloc(safe) {
            return Ok(idx);
        }
        // Pool saturated by quarantined indices: wait for GPU idle and reclaim the oldest. Only
        // an idle device makes that safe: an index a command buffer still reads would be displaced
        // (a wait from a completion handler, or one that times out, refuses instead).
        self.device
            .wait_idle(Duration::from_secs(5))
            .map_err(|e| format!("texture descriptor index pool exhausted: {e:?}"))?
            .then_some(())
            .ok_or_else(|| "texture descriptor index pool exhausted, device not idle in 5 s".to_string())?;
        lock(&self.tex_pool)
            .alloc_after_idle()
            .ok_or_else(|| "texture descriptor index pool exhausted".to_string())
    }

    pub fn release_texture_index(&self, idx: u32) {
        let cur = self.current_gen();
        lock(&self.tex_pool).release(idx, cur);
    }

    pub fn alloc_sampler_index(&self) -> Result<u32, String> {
        let safe = self.safe_gen();
        if let Some(idx) = lock(&self.samp_pool).alloc(safe) {
            return Ok(idx);
        }
        self.device
            .wait_idle(Duration::from_secs(5))
            .map_err(|e| format!("sampler descriptor index pool exhausted: {e:?}"))?
            .then_some(())
            .ok_or_else(|| "sampler descriptor index pool exhausted, device not idle in 5 s".to_string())?;
        lock(&self.samp_pool)
            .alloc_after_idle()
            .ok_or_else(|| "sampler descriptor index pool exhausted".to_string())
    }

    pub fn release_sampler_index(&self, idx: u32) {
        let cur = self.current_gen();
        lock(&self.samp_pool).release(idx, cur);
    }

    /// Assigns Set 1 sampler indices for a pipeline's `NumberedSampler`s.
    /// Deduplicates `Constexpr(words)` per device so repeated pipelines share the same
    /// refcounted Set 1 slot without exhausting the 3,999-slot sampler pool.
    pub fn number_pipeline_samplers(
        &self,
        samplers: &[NumberedSampler],
    ) -> Result<Vec<u32>, Error> {
        let mut ids = Vec::with_capacity(samplers.len());
        for s in samplers {
            match *s {
                NumberedSampler::Constexpr(words) => {
                    let mut map = lock(&self.constexpr_samplers);
                    if let Some(&existing) = map.get(&words) {
                        ids.push(existing);
                    } else {
                        let idx = self
                            .alloc_sampler_index()
                            .map_err(|_| Error::Vulkan {
                                call: "alloc_constexpr_sampler_index",
                                result: ash::vk::Result::ERROR_OUT_OF_POOL_MEMORY,
                            })?;
                        map.insert(words, idx);
                        ids.push(idx);
                    }
                }
                _ => ids.push(0),
            }
        }
        Ok(ids)
    }

    pub fn readback_queue(&self) -> Result<&CommandQueue, String> {
        if let Some(q) = self.readback_queue.get() {
            return Ok(q);
        }
        let q = self
            .device
            .new_command_queue(64)
            .map_err(|e| format!("readback_queue: {e:?}"))?;
        Ok(self.readback_queue.get_or_init(|| q))
    }
}

/// C handle `Xm2vDevice`.
pub struct Xm2vDevice {
    pub inner: Arc<DeviceInner>,
}

/// C handle `Xm2vBuffer`.
pub struct Xm2vBuffer {
    pub dev: Arc<DeviceInner>,
    pub buffer: Buffer,
    /// Backing block(s) held for the buffer's lifetime (dropped after `buffer`).
    pub _blocks: Vec<Block>,
    /// Original caller pointer when backed by `import_host_memory`, so `contents()`
    /// still answers the pointer even though `Buffer::contents()` is `None` for imports.
    pub host_ptr: Option<NonNull<u8>>,
    /// True iff backed by `import_host_memory` (zero-copy over caller pages).
    pub imported: bool,
    /// True iff `MTLResourceStorageModeManaged`.
    pub managed: bool,
}

/// C handle `Xm2vTexture`.
pub struct Xm2vTexture {
    pub dev: Arc<DeviceInner>,
    pub texture: Texture,
    pub index: Option<u32>,
}

impl Drop for Xm2vTexture {
    fn drop(&mut self) {
        if let Some(idx) = self.index.take() {
            self.dev.release_texture_index(idx);
        }
    }
}

/// C handle `Xm2vSampler`.
pub struct Xm2vSampler {
    pub dev: Arc<DeviceInner>,
    pub sampler: SamplerState,
    pub index: u32,
}

impl Drop for Xm2vSampler {
    fn drop(&mut self) {
        self.dev.release_sampler_index(self.index);
    }
}

/// C handle `Xm2vLibrary`.
pub struct Xm2vLibrary {
    pub library: Library,
    /// Cached non-extern function names in table order.
    pub fn_names: Vec<String>,
    /// Cached extern function names in table order.
    pub extern_names: Vec<String>,
}

impl Xm2vLibrary {
    pub fn new(library: Library) -> Self {
        let mut fn_names = Vec::new();
        let mut extern_names = Vec::new();
        for info in library.functions() {
            if info.stage == FunctionStage::Extern {
                extern_names.push(info.name.to_owned());
            } else {
                fn_names.push(info.name.to_owned());
            }
        }
        Self {
            library,
            fn_names,
            extern_names,
        }
    }
}

/// C handle `Xm2vFunction`.
pub struct Xm2vFunction {
    pub function: Function,
    pub constants: FunctionConstantValues,
    pub specialized: bool,
    pub specialized_name: Option<String>,
    pub precompiled: bool,
}

impl Xm2vFunction {
    pub fn function_descriptor(&self) -> FunctionDescriptor {
        let mut fd = FunctionDescriptor::new(self.function.clone());
        fd.constants = self.constants.clone();
        fd.specialized = self.specialized || !self.constants.is_empty();
        fd
    }

    pub fn linked_function(&self) -> LinkedFunction {
        let mut lf = LinkedFunction::new(self.function.clone());
        lf.constants = self.constants.clone();
        lf.specialized_name = self.specialized_name.clone();
        lf.specialized = self.specialized
            || !self.constants.is_empty()
            || self.specialized_name.is_some();
        lf.precompiled = self.precompiled;
        lf
    }

    /// Maps `FunctionStage` to Metal's `MTLFunctionType` raw integer value.
    pub fn metal_function_type(&self) -> u32 {
        match self.function.info().stage {
            FunctionStage::Vertex => 1,
            FunctionStage::Fragment => 2,
            FunctionStage::Kernel => 3,
            FunctionStage::Visible | FunctionStage::Exported | FunctionStage::Extern => 5,
            FunctionStage::Intersection => 6,
            FunctionStage::Mesh => 7,
            FunctionStage::Object => 8,
            _ => 0,
        }
    }
}

/// C handle `Xm2vComputePipeline`.
pub struct Xm2vComputePipeline {
    pub pso: Arc<ComputePipelineState>,
}

/// C handle `Xm2vRenderPipeline`.
pub struct Xm2vRenderPipeline {
    pub pso: Arc<RenderPipelineState>,
}

/// C handle `Xm2vTilePipeline`: the state of a tile function, which no draw reads.
pub struct Xm2vTilePipeline {
    pub pso: Arc<TileRenderPipelineState>,
}

/// Completion waiter for `xm2v_command_buffer_wait_until_completed` with a finite timeout.
pub struct CompletionLatch {
    done: Mutex<bool>,
    cv: Condvar,
}

impl CompletionLatch {
    pub fn new() -> Arc<Self> {
        Arc::new(Self {
            done: Mutex::new(false),
            cv: Condvar::new(),
        })
    }

    pub fn signal(&self) {
        *lock(&self.done) = true;
        self.cv.notify_all();
    }

    pub fn wait_timeout(&self, timeout: Duration) -> bool {
        let guard = lock(&self.done);
        if *guard {
            return true;
        }
        let (guard, _) = self
            .cv
            .wait_timeout_while(guard, timeout, |done| !*done)
            .unwrap_or_else(PoisonError::into_inner);
        *guard
    }
}

/// C handle `Xm2vQueue`.
pub struct Xm2vQueue {
    pub dev: Arc<DeviceInner>,
    pub queue: CommandQueue,
}

/// C handle `Xm2vCommandBuffer`.
pub struct Xm2vCommandBuffer {
    pub dev: Arc<DeviceInner>,
    pub cb: CommandBuffer,
    pub cb_gen: u64,
    pub committed: AtomicBool,
    pub completion: Arc<CompletionLatch>,
}

impl Drop for Xm2vCommandBuffer {
    fn drop(&mut self) {
        if !self.committed.load(Ordering::Acquire) {
            self.dev.finish_cb(self.cb_gen);
        }
    }
}

/// C handle `Xm2vSharedEventHandle`.
pub struct Xm2vSharedEventHandle {
    pub event: SharedEvent,
}

/// Matches `metal2vulkan-runtime/src/texture.rs`'s `reached(pf, usage_taken(d))` rule:
/// a Set 1 texture index must be provided iff shaders or colour attachment reads can reach it.
pub fn texture_needs_index(pf: PixelFormat, raw_usage: TextureUsage) -> bool {
    let usage = if raw_usage.is_empty() {
        TextureUsage::SHADER_READ
            | TextureUsage::SHADER_WRITE
            | TextureUsage::RENDER_TARGET
            | TextureUsage::PIXEL_FORMAT_VIEW
    } else if raw_usage.contains(TextureUsage::BLOCK_WRITES_ONLY) {
        raw_usage | TextureUsage::SHADER_WRITE
    } else {
        raw_usage
    };
    usage.intersects(TextureUsage::SHADER_READ | TextureUsage::SHADER_WRITE)
        || (usage.contains(TextureUsage::RENDER_TARGET)
            && !metal2vulkan::metal::format::is_depth_stencil(pf))
}

/// Maps IOSurface OSType + `kIOSurfaceYCbCrMatrix` attachment string to `(YCbCrRange, YCbCrMatrix)`.
pub fn ycbcr_range_matrix(
    surface_pixel_format: u32,
    matrix_str: Option<&str>,
) -> (YCbCrRange, YCbCrMatrix) {
    let fourcc = surface_pixel_format.to_be_bytes();
    let range = match &fourcc {
        b"420f" | b"422f" | b"444f" | b"xf20" | b"xf22" | b"xf44" | b"pf20" | b"pf22" | b"pf44" => {
            YCbCrRange::Full
        }
        _ => YCbCrRange::Video,
    };
    let matrix = match matrix_str {
        Some("ITU_R_709_2") | Some("SMPTE_240M_1995") => YCbCrMatrix::Bt709,
        Some("ITU_R_2020") => YCbCrMatrix::Bt2020,
        _ => YCbCrMatrix::Bt601,
    };
    (range, matrix)
}

/// The `MTLGPUFamily` values the device answers yes to. Apple7 is what programs ask for before they use simdgroup
/// matrices and reductions (llama.cpp, MPS), which the translator lowers. Of the families from Apple4 on, sparse textures
/// are not there, and tile render pipelines only in part: a multisampled one, and imageblock data or threadgroup memory
/// shared with fragment functions, are refused. Metal3 stays no: it promises mesh shaders.
pub fn supports_family(_dev: &DeviceInner, family: i64) -> bool {
    matches!(
        family,
        1001..=1007 // MTLGPUFamilyApple1..Apple7
            | 2001 | 2002 // MTLGPUFamilyMac1..Mac2
            | 3001 | 3002 | 3003 // MTLGPUFamilyCommon1..Common3
            | 4001 | 4002 // MTLGPUFamilyMacCatalyst1..2
    )
}
