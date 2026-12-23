// SPDX-License-Identifier: GPL-2.0-or-later
//! C ABI bridge over `metal2vulkan` and the rewritten `metal2vulkan-runtime` for xnulinux.

mod arg_enc;
mod refl;
mod state;

use crate::arg_enc::Xm2vArgumentEncoder;
use crate::state::{
    supports_family, texture_needs_index, ycbcr_range_matrix, CompletionLatch, DeviceInner, Sha256,
    Xm2vBuffer, Xm2vCommandBuffer, Xm2vComputePipeline, Xm2vDevice, Xm2vFunction, Xm2vLibrary,
    Xm2vQueue, Xm2vRenderPipeline, Xm2vSampler, Xm2vSharedEventHandle, Xm2vTexture,
    Xm2vTilePipeline,
};
use ash::vk;
use metal2vulkan::bind::SamplerDescriptor;
use metal2vulkan::library::{FunctionConstantValue, FunctionConstantValues, Library};
use metal2vulkan::metal::state::{DepthStencilDescriptor, StencilDescriptor};
use metal2vulkan::metal::{
    BlendFactor, BlendOperation, ColorWriteMask, CompareFunction, CullMode, DataType,
    DepthClipMode, IndexType, PixelFormat, PrimitiveTopologyClass, PrimitiveType,
    SamplerAddressMode, SamplerBorderColor, SamplerMinMagFilter, SamplerMipFilter, StencilOperation, TextureSwizzle,
    TextureSwizzleChannels, TextureType, TextureUsage, TriangleFillMode, VertexFormat,
    VertexStepFunction, Winding,
};
use metal2vulkan::pipeline::{
    ColorAttachmentDescriptor, ComputePipelineDescriptor, LinkedFunctions,
    RenderPipelineDescriptor, StageSource, TileRenderPipelineDescriptor,
    VertexAttributeDescriptor, VertexBufferLayoutDescriptor, VertexDescriptor,
};
use metal2vulkan::Budget;
use metal2vulkan_runtime::{
    BlitCommandEncoder, BlitOption, BufferLayout, ClearColor, CommandBufferStatus,
    ComputeCommandEncoder, DepthStencilState, Device, DeviceOptions, DispatchType, Event, Fence,
    HostBytes, IndexBuffer, Instance, LoadAction, MemoryClass, MultisampleDepthResolveFilter,
    MultisampleStencilResolveFilter, Region, RenderCommandEncoder, RenderPassDescriptor, Resource,
    ResourceStateCommandEncoder, ResourceUsage, ScissorRect, SharedEvent, SparseHeap,
    SparsePageSize, SparseTextureMapping, SparseTextureMappingMode, StorageMode, StoreAction,
    TextureDescriptor, TextureLevelQuery, TexturePlace, Viewport, VisibilityResultMode, MAX_BUFFER_LENGTH,
};
use std::cell::RefCell;
use std::ffi::{c_char, c_void, CStr};
use std::path::PathBuf;
use std::ptr::NonNull;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, OnceLock};
use std::time::Duration;

thread_local! {
    static LAST_ERR: RefCell<Vec<u8>> = const { RefCell::new(Vec::new()) };
}

fn trace_errors() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| std::env::var_os("XNU_CPU_METAL_TRACE").is_some())
}

fn stderr_line(line: &str) {
    use std::io::Write;
    let _ = writeln!(std::io::stderr().lock(), "{line}");
}

fn set_error(msg: impl Into<String>) {
    let s = msg.into();
    if trace_errors() {
        stderr_line(&format!("xm2v: {s}"));
    }
    LAST_ERR.with(|cell| {
        let mut buf = cell.borrow_mut();
        buf.clear();
        buf.extend(s.bytes().filter(|&b| b != 0));
        buf.push(0);
    });
}

fn guard<T>(fallback: T, f: impl FnOnce() -> Result<T, String>) -> T {
    match std::panic::catch_unwind(std::panic::AssertUnwindSafe(f)) {
        Ok(Ok(v)) => v,
        Ok(Err(e)) => {
            set_error(e);
            fallback
        }
        Err(p) => {
            let msg = p
                .downcast_ref::<String>()
                .map(String::as_str)
                .or_else(|| p.downcast_ref::<&str>().copied())
                .unwrap_or("unknown panic");
            set_error(format!("panic: {msg}"));
            fallback
        }
    }
}

fn boxed<T>(v: T) -> *mut T {
    Box::into_raw(Box::new(v))
}

fn get<'a, T>(p: *const T) -> Result<&'a T, String> {
    unsafe { p.as_ref() }.ok_or_else(|| "null handle".to_string())
}

fn get_mut<'a, T>(p: *mut T) -> Result<&'a mut T, String> {
    unsafe { p.as_mut() }.ok_or_else(|| "null handle".to_string())
}

fn take_box<T>(p: *mut T) -> Result<Box<T>, String> {
    if p.is_null() {
        Err("null handle".to_string())
    } else {
        Ok(unsafe { Box::from_raw(p) })
    }
}

fn release<T>(p: *mut T) {
    if !p.is_null() {
        drop(unsafe { Box::from_raw(p) });
    }
}

fn copy_str(s: &str, out: *mut c_char, size: usize) -> usize {
    if !out.is_null() && size > 0 {
        let n = s.len().min(size - 1);
        unsafe {
            std::ptr::copy_nonoverlapping(s.as_ptr(), out.cast::<u8>(), n);
            *out.add(n) = 0;
        }
    }
    s.len()
}

fn cstr_opt(p: *const c_char) -> Option<String> {
    if p.is_null() {
        return None;
    }
    let s = unsafe { CStr::from_ptr(p) }.to_string_lossy().into_owned();
    if s.is_empty() {
        None
    } else {
        Some(s)
    }
}

fn malloc_str(s: &str) -> *mut c_char {
    let p = unsafe { libc::malloc(s.len() + 1) }.cast::<u8>();
    if !p.is_null() {
        unsafe {
            std::ptr::copy_nonoverlapping(s.as_ptr(), p, s.len());
            *p.add(s.len()) = 0;
        }
    }
    p.cast()
}

fn raw_enum<T: TryFrom<u32>>(v: u64, what: &str) -> Result<T, String>
where
    T::Error: std::fmt::Debug,
{
    u32::try_from(v)
        .ok()
        .and_then(|x| T::try_from(x).ok())
        .ok_or_else(|| format!("invalid {what}: {v}"))
}

fn narrow(v: u64, what: &str) -> Result<u32, String> {
    u32::try_from(v).map_err(|_| format!("{what} {v} does not fit 32 bits"))
}

fn storage_mode_from_opts(resource_options: u64) -> Result<StorageMode, String> {
    match (resource_options >> 4) & 0xF {
        0 => Ok(StorageMode::Shared),
        1 => Ok(StorageMode::Managed),
        2 => Ok(StorageMode::Private),
        3 => Ok(StorageMode::Memoryless),
        other => Err(format!("invalid storage mode in resource_options: {other}")),
    }
}

fn raw_load(v: u64) -> Result<LoadAction, String> {
    match v {
        0 => Ok(LoadAction::DontCare),
        1 => Ok(LoadAction::Load),
        2 => Ok(LoadAction::Clear),
        _ => Err(format!("invalid load_action: {v}")),
    }
}

fn raw_store(v: u64) -> Result<StoreAction, String> {
    match v {
        0 => Ok(StoreAction::DontCare),
        1 => Ok(StoreAction::Store),
        2 => Ok(StoreAction::MultisampleResolve),
        3 => Ok(StoreAction::StoreAndMultisampleResolve),
        4 => Ok(StoreAction::Unknown),
        5 => Ok(StoreAction::CustomSampleDepthStore),
        _ => Err(format!("invalid store_action: {v}")),
    }
}

fn raw_depth_resolve(v: u64) -> Result<MultisampleDepthResolveFilter, String> {
    match v {
        0 => Ok(MultisampleDepthResolveFilter::Sample0),
        1 => Ok(MultisampleDepthResolveFilter::Min),
        2 => Ok(MultisampleDepthResolveFilter::Max),
        _ => Err(format!("invalid depth_resolve_filter: {v}")),
    }
}

fn raw_stencil_resolve(v: u64) -> Result<MultisampleStencilResolveFilter, String> {
    match v {
        0 => Ok(MultisampleStencilResolveFilter::Sample0),
        1 => Ok(MultisampleStencilResolveFilter::DepthResolvedSample),
        _ => Err(format!("invalid stencil_resolve_filter: {v}")),
    }
}

fn raw_resource_usage(v: u64) -> Result<ResourceUsage, String> {
    let mut u = ResourceUsage::READ;
    let mut any = false;
    if v & 1 != 0 {
        u = ResourceUsage::READ;
        any = true;
    }
    if v & 2 != 0 {
        u = if any { u | ResourceUsage::WRITE } else { ResourceUsage::WRITE };
        any = true;
    }
    if v & 4 != 0 {
        u = if any { u | ResourceUsage::SAMPLE } else { ResourceUsage::SAMPLE };
        any = true;
    }
    if !any {
        // MTLResourceUsage(0) -> default READ
        return Ok(ResourceUsage::READ);
    }
    Ok(u)
}

fn swizzle_channels(v: u32) -> Result<TextureSwizzleChannels, String> {
    let one = |shift: u32| {
        raw_enum::<TextureSwizzle>(u64::from((v >> shift) & 0xff), "TextureSwizzle")
    };
    Ok(TextureSwizzleChannels::new(
        one(0)?,
        one(8)?,
        one(16)?,
        one(24)?,
    ))
}

/* ---- C descriptor structs (must match include/xnu_m2v.h) ---- */

#[repr(C)]
pub struct Xm2vTextureDesc {
    pub texture_type: u64,
    pub pixel_format: u64,
    pub width: u64,
    pub height: u64,
    pub depth: u64,
    pub mipmap_level_count: u64,
    pub sample_count: u64,
    pub array_length: u64,
    pub resource_options: u64,
    pub usage: u64,
    pub swizzle: u32,
}

#[repr(C)]
pub struct Xm2vColorAttachmentDesc {
    pub pixel_format: u64,
    pub blending_enabled: bool,
    pub rgb_blend_op: u64,
    pub alpha_blend_op: u64,
    pub src_rgb_blend: u64,
    pub dst_rgb_blend: u64,
    pub src_alpha_blend: u64,
    pub dst_alpha_blend: u64,
    pub write_mask: u64,
}

#[repr(C)]
pub struct Xm2vVertexAttribute {
    pub index: u32,
    pub format: u64,
    pub offset: u32,
    pub buffer_index: u32,
}

#[repr(C)]
pub struct Xm2vVertexLayout {
    pub index: u32,
    pub stride: u64,
    pub step_function: u64,
    pub step_rate: u32,
    pub dynamic_stride: bool,
}

#[repr(C)]
pub struct Xm2vRenderPipelineDesc {
    pub vertex_function: *mut Xm2vFunction,
    pub fragment_function: *mut Xm2vFunction,
    pub color_attachment_count: u32,
    pub color_attachments: [Xm2vColorAttachmentDesc; 8],
    pub depth_attachment_pixel_format: u64,
    pub stencil_attachment_pixel_format: u64,
    pub sample_count: u64,
    pub alpha_to_coverage: bool,
    pub alpha_to_one: bool,
    pub rasterization_enabled: bool,
    pub input_primitive_topology: u64,
    pub vertex_linked_functions: *const *mut Xm2vFunction,
    pub vertex_linked_function_count: u32,
    pub vertex_private_linked_functions: *const *mut Xm2vFunction,
    pub vertex_private_linked_function_count: u32,
    pub fragment_linked_functions: *const *mut Xm2vFunction,
    pub fragment_linked_function_count: u32,
    pub fragment_private_linked_functions: *const *mut Xm2vFunction,
    pub fragment_private_linked_function_count: u32,
    pub vertex_attributes: *const Xm2vVertexAttribute,
    pub vertex_attribute_count: u32,
    pub vertex_layouts: *const Xm2vVertexLayout,
    pub vertex_layout_count: u32,
}

#[repr(C)]
pub struct Xm2vTilePipelineDesc {
    pub tile_function: *mut Xm2vFunction,
    pub linked_functions: *const *mut Xm2vFunction,
    pub linked_function_count: u32,
    pub private_linked_functions: *const *mut Xm2vFunction,
    pub private_linked_function_count: u32,
    pub color_pixel_formats: [u64; 8],
    pub sample_count: u64,
    pub threadgroup_size_matches_tile_size: bool,
    pub max_total_threads_per_threadgroup: u64,
    pub max_call_stack_depth: u64,
    pub required_threads_per_threadgroup: [u64; 3],
}

#[repr(C)]
pub struct Xm2vRenderPassAttachment {
    pub texture: *mut Xm2vTexture,
    pub level: u64,
    pub slice: u64,
    pub depth_plane: u64,
    pub resolve_texture: *mut Xm2vTexture,
    pub resolve_level: u64,
    pub resolve_slice: u64,
    pub resolve_depth_plane: u64,
    pub load_action: u64,
    pub store_action: u64,
    pub store_action_options: u64,
}

#[repr(C)]
pub struct Xm2vRenderPassColorAttachment {
    pub at: Xm2vRenderPassAttachment,
    pub clear_r: f64,
    pub clear_g: f64,
    pub clear_b: f64,
    pub clear_a: f64,
}

#[repr(C)]
pub struct Xm2vRenderPassDesc {
    pub color_attachment_count: u32,
    pub color_attachments: [Xm2vRenderPassColorAttachment; 8],
    pub depth: Xm2vRenderPassAttachment,
    pub clear_depth: f64,
    pub depth_resolve_filter: u64,
    pub stencil: Xm2vRenderPassAttachment,
    pub clear_stencil: u32,
    pub stencil_resolve_filter: u64,
    pub visibility_result_buffer: *mut Xm2vBuffer,
    pub render_target_array_length: u64,
    pub render_target_width: u64,
    pub render_target_height: u64,
    pub default_raster_sample_count: u64,
    pub tile_width: u64,
    pub tile_height: u64,
    pub threadgroup_memory_length: u64,
}

#[repr(C)]
pub struct Xm2vViewport {
    pub x: f64,
    pub y: f64,
    pub w: f64,
    pub h: f64,
    pub znear: f64,
    pub zfar: f64,
}

#[repr(C)]
pub struct Xm2vScissorRect {
    pub x: u64,
    pub y: u64,
    pub w: u64,
    pub h: u64,
}

#[repr(C)]
pub struct Xm2vSamplerDesc {
    pub min_filter: u64,
    pub mag_filter: u64,
    pub mip_filter: u64,
    pub s_address_mode: u64,
    pub t_address_mode: u64,
    pub r_address_mode: u64,
    pub max_anisotropy: u64,
    pub compare_function: u64,
    pub lod_min_clamp: f32,
    pub lod_max_clamp: f32,
    pub normalized_coordinates: bool,
    pub border_color: u64,
}

#[repr(C)]
pub struct Xm2vStencilDesc {
    pub enabled: bool,
    pub stencil_compare_function: u64,
    pub stencil_failure_operation: u64,
    pub depth_failure_operation: u64,
    pub depth_stencil_pass_operation: u64,
    pub read_mask: u32,
    pub write_mask: u32,
}

#[repr(C)]
pub struct Xm2vDepthStencilDesc {
    pub depth_compare_function: u64,
    pub depth_write_enabled: bool,
    pub front_face_stencil: Xm2vStencilDesc,
    pub back_face_stencil: Xm2vStencilDesc,
}

#[repr(C)]
pub struct Xm2vConstant {
    pub data_type: u64,
    pub index: u32,
    pub name: *const c_char,
    pub bytes: *const c_void,
    pub length: usize,
}

pub type Xm2vDeallocatorFn = extern "C" fn(*mut c_void, u64, *mut c_void);
pub type Xm2vSharedEventNotifyFn = extern "C" fn(*mut c_void, u64);

/* ---- Error ---- */

#[no_mangle]
pub extern "C" fn xm2v_last_error() -> *const c_char {
    LAST_ERR.with(|cell| {
        let buf = cell.borrow();
        if buf.is_empty() {
            c"".as_ptr()
        } else {
            buf.as_ptr().cast::<c_char>()
        }
    })
}

/* ---- Device ---- */

#[no_mangle]
pub extern "C" fn xm2v_device_open(
    loader_path: *const c_char,
    icd_json_path: *const c_char,
    cache_dir: *const c_char,
) -> *mut Xm2vDevice {
    xm2v_device_open_direct(loader_path, std::ptr::null_mut(), icd_json_path, cache_dir)
}

#[no_mangle]
pub extern "C" fn xm2v_device_open_direct(
    loader_path: *const c_char,
    direct_driver_pfn: *mut c_void,
    icd_json_path: *const c_char,
    cache_dir: *const c_char,
) -> *mut Xm2vDevice {
    guard(std::ptr::null_mut(), || {
        let use_direct = !direct_driver_pfn.is_null();
        let prev_icd = std::env::var_os("VK_ICD_FILENAMES");
        let prev_drv = std::env::var_os("VK_DRIVER_FILES");
        let icd_opt = if use_direct {
            None
        } else {
            cstr_opt(icd_json_path)
        };
        if let Some(ref icd) = icd_opt {
            unsafe {
                std::env::set_var("VK_ICD_FILENAMES", icd);
                std::env::set_var("VK_DRIVER_FILES", icd);
            }
        }

        let open_res = (|| -> Result<Xm2vDevice, String> {
            let loader = cstr_opt(loader_path).map(PathBuf::from);
            let instance = if use_direct {
                let pfn: vk::PFN_vkGetInstanceProcAddr =
                    unsafe { std::mem::transmute(direct_driver_pfn) };
                unsafe { Instance::with_drivers(loader.as_deref(), &[], &[pfn]) }
            } else {
                unsafe { Instance::with_drivers(loader.as_deref(), &[], &[]) }
            }
            .map_err(|e| format!("Instance::with_drivers: {e:?}"))?;

            let pds = instance
                .physical_devices()
                .map_err(|e| format!("physical_devices: {e:?}"))?;
            if pds.is_empty() {
                return Err("no Vulkan physical devices found".to_string());
            }

            let cache_path = cstr_opt(cache_dir).map(PathBuf::from);
            let mut chosen = None;
            let mut last_err = String::new();
            for pd in &pds {
                let mut opts = DeviceOptions::default();
                if let Some(ref cache) = cache_path {
                    let disk_mb: u64 = std::env::var("XNU_CPU_METAL_CACHE_MAX_MB")
                        .ok()
                        .and_then(|v| v.parse().ok())
                        .filter(|&v| v >= 16)
                        .unwrap_or(512);
                    opts.pipeline_cache_dir = Some(cache.clone());
                    opts.pipeline_cache_cap = Some(disk_mb << 20);
                }
                match Device::new(pd, opts) {
                    Ok(dev) => {
                        chosen = Some(dev);
                        break;
                    }
                    Err(e) => {
                        last_err = format!("{e:?}");
                    }
                }
            }
            let device = chosen.ok_or_else(|| format!("Device::new failed: {last_err}"))?;

            let (name, max_wg) = {
                let raw = device.raw();
                let props =
                    unsafe { raw.instance.get_physical_device_properties(raw.physical_device) };
                let name = unsafe { CStr::from_ptr(props.device_name.as_ptr()) }
                    .to_string_lossy()
                    .into_owned();
                let wg = props.limits.max_compute_work_group_size;
                let max_wg = [
                    u64::from(wg[0].min(1024)),
                    u64::from(wg[1].min(1024)),
                    u64::from(wg[2].min(1024)),
                ];
                (name, max_wg)
            };

            let inner = DeviceInner::new(instance, device, name, max_wg, cache_path)
                .map_err(|e| format!("DeviceInner::new: {e:?}"))?;
            Ok(Xm2vDevice { inner })
        })();

        if icd_opt.is_some() {
            unsafe {
                match prev_icd {
                    Some(v) => std::env::set_var("VK_ICD_FILENAMES", v),
                    None => std::env::remove_var("VK_ICD_FILENAMES"),
                }
                match prev_drv {
                    Some(v) => std::env::set_var("VK_DRIVER_FILES", v),
                    None => std::env::remove_var("VK_DRIVER_FILES"),
                }
            }
        }
        Ok(boxed(open_res?))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_device_release(dev: *mut Xm2vDevice) {
    release(dev);
}

#[no_mangle]
pub extern "C" fn xm2v_device_name(
    dev: *const Xm2vDevice,
    out: *mut c_char,
    size: usize,
) -> usize {
    guard(0, || Ok(copy_str(&get(dev)?.inner.name, out, size)))
}

#[no_mangle]
pub extern "C" fn xm2v_device_max_buffer_length(_dev: *const Xm2vDevice) -> u64 {
    MAX_BUFFER_LENGTH
}

#[no_mangle]
pub extern "C" fn xm2v_device_max_threads_per_threadgroup(
    dev: *const Xm2vDevice,
    out: *mut u64,
) -> bool {
    guard(false, || {
        let dev = get(dev)?;
        if out.is_null() {
            return Err("null out".to_string());
        }
        let s = dev.inner.max_workgroup_size;
        unsafe {
            *out.add(0) = s[0];
            *out.add(1) = s[1];
            *out.add(2) = s[2];
        }
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_device_supports_family(dev: *const Xm2vDevice, family: i64) -> bool {
    guard(false, || Ok(supports_family(&get(dev)?.inner, family)))
}

#[no_mangle]
pub extern "C" fn xm2v_device_supports_texture_sample_count(
    dev: *const Xm2vDevice,
    count: u64,
) -> bool {
    guard(false, || {
        let Ok(c) = u32::try_from(count) else {
            return Ok(false);
        };
        Ok(get(dev)?.inner.device.supports_texture_sample_count(c))
    })
}

/* ---- Buffers ---- */

/// The block to take for `length` bytes that begin on a page: a page more than they need, for a block that begins inside
/// one. XnuDrm makes no resource of more than 1 GiB, and one of that size begins on a page by itself.
fn aligned_take(length: u64, page: u64) -> u64 {
    let whole = length.next_multiple_of(page);
    if whole + page > 1 << 30 { whole } else { whole + page }
}

fn make_buffer(
    dev: &Arc<DeviceInner>,
    length: u64,
    resource_options: u64,
    bytes: *const c_void,
    page_align: bool,
) -> Result<Xm2vBuffer, String> {
    if length == 0 {
        return Err("buffer length 0".to_string());
    }
    let storage = storage_mode_from_opts(resource_options)?;
    let page: u64 = 16384;

    match storage {
        StorageMode::Shared => {
            let take_len = if page_align { aligned_take(length, page) } else { length };
            let blk = dev
                .device
                .take_block(MemoryClass::Shared, take_len)
                .map_err(|e| format!("take_block(Shared, {take_len}): {e:?}"))?;
            let offset = if page_align {
                if let Some(base) = blk.contents {
                    let addr = base.as_ptr() as u64;
                    (page - (addr % page)) % page
                } else {
                    0
                }
            } else {
                0
            };
            let zero_from = if bytes.is_null() { Some(0) } else { None };
            let buf = dev
                .device
                .new_buffer(blk.id, offset, length, zero_from)
                .map_err(|e| format!("new_buffer(Shared, {length}): {e:?}"))?;
            if !bytes.is_null() {
                let dst = buf
                    .contents()
                    .ok_or_else(|| "shared buffer has no contents".to_string())?;
                unsafe {
                    std::ptr::copy_nonoverlapping(
                        bytes.cast::<u8>(),
                        dst.as_ptr(),
                        length as usize,
                    );
                }
            }
            Ok(Xm2vBuffer {
                dev: Arc::clone(dev),
                buffer: buf,
                _blocks: vec![blk],
                host_ptr: None,
                imported: false,
                managed: false,
            })
        }
        StorageMode::Managed => {
            let take_len = if page_align { aligned_take(length, page) } else { length };
            let sblk = dev
                .device
                .take_block(MemoryClass::Shared, take_len)
                .map_err(|e| format!("take_block(Managed/Shared, {take_len}): {e:?}"))?;
            let offset = if page_align {
                if let Some(base) = sblk.contents {
                    let addr = base.as_ptr() as u64;
                    (page - (addr % page)) % page
                } else {
                    0
                }
            } else {
                0
            };
            let host_base = sblk
                .contents
                .ok_or_else(|| "managed shared block has no contents".to_string())?;
            let copied = if !bytes.is_null() {
                unsafe {
                    std::ptr::copy_nonoverlapping(
                        bytes.cast::<u8>(),
                        host_base.as_ptr().add(offset as usize),
                        length as usize,
                    );
                }
                length
            } else {
                unsafe {
                    host_base
                        .as_ptr()
                        .add(offset as usize)
                        .write_bytes(0, length as usize);
                }
                0
            };
            let mut blocks = vec![sblk];
            let copy_arg = if dev.device.has_unified_memory() {
                None
            } else {
                let pblk = dev
                    .device
                    .take_block(MemoryClass::Private, length)
                    .map_err(|e| format!("take_block(Managed/Private, {length}): {e:?}"))?;
                let id = pblk.id;
                blocks.push(pblk);
                Some((id, 0))
            };
            let buf = dev
                .device
                .new_managed_buffer((blocks[0].id, offset), copy_arg, length, copied)
                .map_err(|e| format!("new_managed_buffer({length}): {e:?}"))?;
            Ok(Xm2vBuffer {
                dev: Arc::clone(dev),
                buffer: buf,
                _blocks: blocks,
                host_ptr: None,
                imported: false,
                managed: true,
            })
        }
        StorageMode::Private => {
            if !bytes.is_null() {
                return Err("newBufferWithBytes does not support Private storage".to_string());
            }
            let blk = dev
                .device
                .take_block(MemoryClass::Private, length)
                .map_err(|e| format!("take_block(Private, {length}): {e:?}"))?;
            let buf = dev
                .device
                .new_buffer(blk.id, 0, length, Some(0))
                .map_err(|e| format!("new_buffer(Private, {length}): {e:?}"))?;
            Ok(Xm2vBuffer {
                dev: Arc::clone(dev),
                buffer: buf,
                _blocks: vec![blk],
                host_ptr: None,
                imported: false,
                managed: false,
            })
        }
        StorageMode::Memoryless => Err("buffer cannot use Memoryless storage".to_string()),
    }
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_new(
    dev: *mut Xm2vDevice,
    length: u64,
    resource_options: u64,
    bytes: *const c_void,
) -> *mut Xm2vBuffer {
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        Ok(boxed(make_buffer(dev, length, resource_options, bytes, false)?))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_new_page_aligned(
    dev: *mut Xm2vDevice,
    length: u64,
    resource_options: u64,
    bytes: *const c_void,
) -> *mut Xm2vBuffer {
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        Ok(boxed(make_buffer(dev, length, resource_options, bytes, true)?))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_new_no_copy(
    dev: *mut Xm2vDevice,
    ptr: *mut c_void,
    length: u64,
    resource_options: u64,
) -> *mut Xm2vBuffer {
    xm2v_buffer_new_no_copy_dealloc(
        dev,
        ptr,
        length,
        resource_options,
        None,
        std::ptr::null_mut(),
    )
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_new_no_copy_dealloc(
    dev: *mut Xm2vDevice,
    ptr: *mut c_void,
    length: u64,
    resource_options: u64,
    dealloc_fn: Option<Xm2vDeallocatorFn>,
    dealloc_ctx: *mut c_void,
) -> *mut Xm2vBuffer {
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        let nn = NonNull::new(ptr.cast::<u8>()).ok_or_else(|| "null ptr".to_string())?;
        if length == 0 {
            return Err("buffer length 0".to_string());
        }
        let storage = storage_mode_from_opts(resource_options)?;
        if matches!(storage, StorageMode::Private | StorageMode::Memoryless) {
            return Err(format!("no-copy buffer unsupported storage mode {storage:?}"));
        }
        // XnuCpuMetalPlugin.mm's contract is that a refused buffer runs no deallocator: the plugin
        // then copies the bytes and keeps the deallocator for its copy. The import takes the
        // deallocator, and the block it makes runs it when it goes, also where a later step here
        // refuses the buffer; so what can be refused is asked first, and a refusal after the
        // import disarms the deallocator before the block goes.
        if length > MAX_BUFFER_LENGTH {
            return Err(format!("no-copy buffer of {length} bytes, over {MAX_BUFFER_LENGTH}"));
        }
        let private = if storage == StorageMode::Managed && !dev.device.has_unified_memory() {
            let pblk = dev
                .device
                .take_block(MemoryClass::Private, length)
                .map_err(|e| format!("take_block(Managed/import): {e:?}"))?;
            Some(pblk)
        } else {
            None
        };
        let armed = Arc::new(AtomicBool::new(true));
        let release_cb: Option<Box<dyn FnOnce() + Send>> = dealloc_fn.map(|f| {
            let ptr_addr = ptr as usize;
            let ctx_addr = dealloc_ctx as usize;
            let armed = Arc::clone(&armed);
            Box::new(move || {
                if armed.load(Ordering::Acquire) {
                    f(ptr_addr as *mut c_void, length, ctx_addr as *mut c_void);
                }
            }) as Box<dyn FnOnce() + Send>
        });
        // If import_host_memory fails, `release_cb` is dropped without running.
        let (blk, _mty) = unsafe { dev.device.import_host_memory(nn, length, release_cb) }
            .map_err(|e| format!("import_host_memory(len={length}): {e:?}"))?;

        let made = if storage == StorageMode::Managed {
            match private {
                None => dev
                    .device
                    .new_managed_buffer((blk.id, 0), None, length, length)
                    .map(|b| (b, vec![blk], true))
                    .map_err(|e| format!("new_managed_buffer(import): {e:?}")),
                Some(pblk) => dev
                    .device
                    .new_managed_buffer((blk.id, 0), Some((pblk.id, 0)), length, length)
                    .map(|b| (b, vec![blk, pblk], true))
                    .map_err(|e| format!("new_managed_buffer(import/copy): {e:?}")),
            }
        } else {
            dev.device
                .new_buffer(blk.id, 0, length, None)
                .map(|b| (b, vec![blk], false))
                .map_err(|e| format!("new_buffer(import): {e:?}"))
        };
        let (buf, blocks, managed) = made.inspect_err(|_| armed.store(false, Ordering::Release))?;

        Ok(boxed(Xm2vBuffer {
            dev: Arc::clone(dev),
            buffer: buf,
            _blocks: blocks,
            host_ptr: Some(nn),
            imported: true,
            managed,
        }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_release(buf: *mut Xm2vBuffer) {
    release(buf);
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_contents(buf: *const Xm2vBuffer) -> *mut c_void {
    guard(std::ptr::null_mut(), || {
        let b = get(buf)?;
        Ok(b.buffer
            .contents()
            .or(b.host_ptr)
            .map(|p| p.as_ptr().cast::<c_void>())
            .unwrap_or(std::ptr::null_mut()))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_length(buf: *const Xm2vBuffer) -> u64 {
    guard(0, || Ok(get(buf)?.buffer.length()))
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_gpu_address(buf: *const Xm2vBuffer) -> u64 {
    guard(0, || Ok(get(buf)?.buffer.gpu_address()))
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_did_modify_range(
    buf: *const Xm2vBuffer,
    location: u64,
    length: u64,
) {
    let _ = guard((), || {
        let _ = get(buf)?.buffer.did_modify_range(location, length);
        Ok(())
    });
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_imported(buf: *const Xm2vBuffer) -> bool {
    guard(false, || Ok(get(buf)?.imported))
}

/* ---- Textures ---- */

fn build_texture_descriptor(d: &Xm2vTextureDesc) -> Result<TextureDescriptor, String> {
    let pixel_format: PixelFormat = raw_enum(d.pixel_format, "PixelFormat")?;
    let texture_type: TextureType = raw_enum(d.texture_type, "TextureType")?;
    let mut td = TextureDescriptor::new(
        texture_type,
        pixel_format,
        d.width.max(1) as u32,
        d.height.max(1) as u32,
    );
    td.depth = d.depth.max(1) as u32;
    td.mipmap_level_count = d.mipmap_level_count.max(1) as u32;
    td.sample_count = d.sample_count.max(1) as u32;
    td.array_length = d.array_length.max(1) as u32;
    td.storage_mode = storage_mode_from_opts(d.resource_options)?;
    td.usage = raw_enum::<TextureUsage>(d.usage, "TextureUsage")?;
    td.swizzle = swizzle_channels(d.swizzle)?;
    Ok(td)
}

fn alloc_tex_index_if_needed(
    dev: &DeviceInner,
    pf: PixelFormat,
    usage: TextureUsage,
) -> Result<Option<u32>, String> {
    if texture_needs_index(pf, usage) {
        Ok(Some(dev.alloc_texture_index()?))
    } else {
        Ok(None)
    }
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_new_texture(
    buf: *mut Xm2vBuffer,
    desc: *const Xm2vTextureDesc,
    offset: u64,
    bytes_per_row: u64,
) -> *mut Xm2vTexture {
    guard(std::ptr::null_mut(), || {
        let buf = get(buf)?;
        let td = build_texture_descriptor(get(desc)?)?;
        let idx = alloc_tex_index_if_needed(&buf.dev, td.pixel_format, td.usage)?;
        match buf.buffer.new_texture(&td, idx, offset, bytes_per_row) {
            Ok(texture) => Ok(boxed(Xm2vTexture {
                dev: Arc::clone(&buf.dev),
                texture,
                index: idx,
            })),
            Err(e) => {
                if let Some(i) = idx {
                    buf.dev.release_texture_index(i);
                }
                Err(format!(
                    "buffer.new_texture(fmt={:?} off={offset} bpr={bytes_per_row}): {e:?}",
                    td.pixel_format
                ))
            }
        }
    })
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_new_linear_texture(
    buf: *mut Xm2vBuffer,
    desc: *const Xm2vTextureDesc,
    offset: u64,
    bytes_per_row: u64,
    _bytes_per_image: u64,
) -> *mut Xm2vTexture {
    xm2v_buffer_new_texture(buf, desc, offset, bytes_per_row)
}

#[no_mangle]
pub extern "C" fn xm2v_pixel_format_is_ycbcr(pixel_format: u64) -> bool {
    guard(false, || {
        let pf: PixelFormat = raw_enum(pixel_format, "PixelFormat")?;
        Ok(metal2vulkan::metal::format::ycbcr(pf)
            || metal2vulkan::metal::format::second_plane(pf).is_some())
    })
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_new_texture_with_iosurface_plane(
    buf: *mut Xm2vBuffer,
    desc: *const Xm2vTextureDesc,
    offset: u64,
    bytes_per_row: u64,
    _planar: bool,
) -> *mut Xm2vTexture {
    xm2v_buffer_new_texture(buf, desc, offset, bytes_per_row)
}

#[no_mangle]
pub extern "C" fn xm2v_buffer_new_texture_with_iosurface_ycbcr(
    buf: *mut Xm2vBuffer,
    desc: *const Xm2vTextureDesc,
    luma_offset: u64,
    luma_bytes_per_row: u64,
    _planar: bool,
    surface_pixel_format: u32,
    _surface_plane: u64,
    _surface_width: u64,
    _surface_height: u64,
    chroma_offset: u64,
    chroma_bytes_per_row: u64,
    ycbcr_matrix: *const c_char,
) -> *mut Xm2vTexture {
    guard(std::ptr::null_mut(), || {
        let buf = get(buf)?;
        let td = build_texture_descriptor(get(desc)?)?;
        let matrix_str = cstr_opt(ycbcr_matrix);
        let rm = ycbcr_range_matrix(surface_pixel_format, matrix_str.as_deref());
        let idx = alloc_tex_index_if_needed(&buf.dev, td.pixel_format, td.usage)?;
        let planes = [
            (luma_offset, luma_bytes_per_row),
            (chroma_offset, chroma_bytes_per_row),
        ];
        match buf.buffer.new_ycbcr_texture(&td, idx, planes, rm) {
            Ok(texture) => Ok(boxed(Xm2vTexture {
                dev: Arc::clone(&buf.dev),
                texture,
                index: idx,
            })),
            Err(e) => {
                if let Some(i) = idx {
                    buf.dev.release_texture_index(i);
                }
                Err(format!(
                    "buffer.new_ycbcr_texture(fmt={:?} ostype=0x{surface_pixel_format:08x} luma=({luma_offset},{luma_bytes_per_row}) chroma=({chroma_offset},{chroma_bytes_per_row})): {e:?}",
                    td.pixel_format
                ))
            }
        }
    })
}

/// What a texture of `desc` takes in a heap: its mipmaps, slices and samples counted, as the device lays them out.
#[no_mangle]
pub extern "C" fn xm2v_heap_texture_size_and_align(
    dev: *mut Xm2vDevice,
    desc: *const Xm2vTextureDesc,
    size: *mut u64,
    align: *mut u64,
) -> bool {
    guard(false, || {
        let td = build_texture_descriptor(get(desc)?)?;
        let fit = (get(dev)?.inner.device)
            .heap_texture_size_and_align(&td)
            .map_err(|e| format!("heap_texture_size_and_align({:?}): {e:?}", td.pixel_format))?;
        unsafe {
            *size.as_mut().ok_or("null size")? = fit.size;
            *align.as_mut().ok_or("null align")? = fit.align;
        }
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_texture_new(
    dev: *mut Xm2vDevice,
    desc: *const Xm2vTextureDesc,
) -> *mut Xm2vTexture {
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        let td = build_texture_descriptor(get(desc)?)?;
        let idx = alloc_tex_index_if_needed(dev, td.pixel_format, td.usage)?;
        match dev.device.new_texture(&td, idx) {
            Ok(texture) => Ok(boxed(Xm2vTexture {
                dev: Arc::clone(dev),
                texture,
                index: idx,
            })),
            Err(e) => {
                if let Some(i) = idx {
                    dev.release_texture_index(i);
                }
                Err(format!("new_texture({:?}): {e:?}", td.pixel_format))
            }
        }
    })
}

#[no_mangle]
pub extern "C" fn xm2v_texture_new_view(
    tex: *mut Xm2vTexture,
    pixel_format: u64,
    texture_type: u64,
    level_start: u64,
    level_len: u64,
    slice_start: u64,
    slice_len: u64,
) -> *mut Xm2vTexture {
    guard(std::ptr::null_mut(), || {
        let tex = get(tex)?;
        let pf: PixelFormat = raw_enum(pixel_format, "PixelFormat")?;
        let tt: TextureType = raw_enum(texture_type, "TextureType")?;
        let levels = (level_start as u32)..(level_start.saturating_add(level_len) as u32);
        let slices = (slice_start as u32)..(slice_start.saturating_add(slice_len) as u32);
        let usage = tex.texture.descriptor().usage;
        let idx = alloc_tex_index_if_needed(&tex.dev, pf, usage)?;
        match tex.texture.new_texture_view(pf, tt, levels, slices, idx) {
            Ok(view) => Ok(boxed(Xm2vTexture {
                dev: Arc::clone(&tex.dev),
                texture: view,
                index: idx,
            })),
            Err(e) => {
                if let Some(i) = idx {
                    tex.dev.release_texture_index(i);
                }
                Err(format!("new_texture_view({pf:?}): {e:?}"))
            }
        }
    })
}

#[no_mangle]
pub extern "C" fn xm2v_texture_new_view_with_swizzle(
    tex: *mut Xm2vTexture,
    pixel_format: u64,
    texture_type: u64,
    level_start: u64,
    level_len: u64,
    slice_start: u64,
    slice_len: u64,
    swizzle: u32,
) -> *mut Xm2vTexture {
    guard(std::ptr::null_mut(), || {
        let tex = get(tex)?;
        let pf: PixelFormat = raw_enum(pixel_format, "PixelFormat")?;
        let tt: TextureType = raw_enum(texture_type, "TextureType")?;
        let swz = swizzle_channels(swizzle)?;
        let levels = (level_start as u32)..(level_start.saturating_add(level_len) as u32);
        let slices = (slice_start as u32)..(slice_start.saturating_add(slice_len) as u32);
        let usage = tex.texture.descriptor().usage;
        let idx = alloc_tex_index_if_needed(&tex.dev, pf, usage)?;
        match tex
            .texture
            .new_texture_view_with_swizzle(pf, tt, levels, slices, swz, idx)
        {
            Ok(view) => Ok(boxed(Xm2vTexture {
                dev: Arc::clone(&tex.dev),
                texture: view,
                index: idx,
            })),
            Err(e) => {
                if let Some(i) = idx {
                    tex.dev.release_texture_index(i);
                }
                Err(format!("new_texture_view_with_swizzle({pf:?}): {e:?}"))
            }
        }
    })
}

/* ---- Sparse heaps and textures ---- */

/// A `MTLSparsePageSize`
fn sparse_page_size(raw: u64) -> Result<SparsePageSize, String> {
    match raw {
        101 => Ok(SparsePageSize::Size16),
        102 => Ok(SparsePageSize::Size64),
        103 => Ok(SparsePageSize::Size256),
        _ => Err(format!("no MTLSparsePageSize is {raw}")),
    }
}

/// A coordinate, level or slice in 32 bits: one past them names nothing, or is cut to the level, as Metal does
fn saturated(v: u64) -> u32 {
    u32::try_from(v).unwrap_or(u32::MAX)
}

/// The texels of a tile. `false` where a sparse heap makes no such texture (Metal answers a size of zeros).
#[no_mangle]
pub extern "C" fn xm2v_device_sparse_tile_size(
    dev: *const Xm2vDevice,
    texture_type: u64,
    pixel_format: u64,
    sample_count: u64,
    page_size: u64,
    out: *mut [u64; 3],
) -> bool {
    guard(false, || {
        let tile = get(dev)?.inner.device.sparse_tile_size(
            raw_enum(texture_type, "TextureType")?,
            raw_enum(pixel_format, "PixelFormat")?,
            saturated(sample_count),
            sparse_page_size(page_size)?,
        );
        if let Some(tile) = tile {
            *get_mut(out)? = tile.map(u64::from);
        }
        Ok(tile.is_some())
    })
}

#[no_mangle]
pub extern "C" fn xm2v_sparse_tile_size_in_bytes(page_size: u64) -> u64 {
    guard(0, || Ok(sparse_page_size(page_size)?.tile_bytes()))
}

#[no_mangle]
pub extern "C" fn xm2v_sparse_heap_new(
    dev: *mut Xm2vDevice,
    size: u64,
    page_size: u64,
) -> *mut SparseHeap {
    guard(std::ptr::null_mut(), || {
        let heap = get(dev)?
            .inner
            .device
            .new_sparse_heap(size, sparse_page_size(page_size)?)
            .map_err(|e| format!("new_sparse_heap({size}): {e:?}"))?;
        Ok(boxed(heap))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_sparse_heap_release(heap: *mut SparseHeap) {
    release(heap);
}

#[no_mangle]
pub extern "C" fn xm2v_sparse_heap_size(heap: *const SparseHeap) -> u64 {
    guard(0, || Ok(get(heap)?.size()))
}

#[no_mangle]
pub extern "C" fn xm2v_sparse_heap_used_size(heap: *const SparseHeap) -> u64 {
    guard(0, || Ok(get(heap)?.used_size()))
}

#[no_mangle]
pub extern "C" fn xm2v_sparse_heap_new_texture(
    dev: *mut Xm2vDevice,
    heap: *mut SparseHeap,
    desc: *const Xm2vTextureDesc,
) -> *mut Xm2vTexture {
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        let heap = get(heap)?;
        let td = build_texture_descriptor(get(desc)?)?;
        let idx = alloc_tex_index_if_needed(dev, td.pixel_format, td.usage)?;
        match dev.device.new_sparse_texture(&td, idx, heap) {
            Ok(texture) => Ok(boxed(Xm2vTexture {
                dev: Arc::clone(dev),
                texture,
                index: idx,
            })),
            Err(e) => {
                if let Some(i) = idx {
                    dev.release_texture_index(i);
                }
                Err(format!("new_sparse_texture({:?}): {e:?}", td.pixel_format))
            }
        }
    })
}

#[no_mangle]
pub extern "C" fn xm2v_texture_is_sparse(tex: *const Xm2vTexture) -> bool {
    guard(false, || Ok(get(tex)?.texture.is_sparse()))
}

#[no_mangle]
pub extern "C" fn xm2v_texture_first_mipmap_in_tail(tex: *const Xm2vTexture) -> u64 {
    guard(0, || Ok(get(tex)?.texture.first_mipmap_in_tail().into()))
}

#[no_mangle]
pub extern "C" fn xm2v_texture_tail_size_in_bytes(tex: *const Xm2vTexture) -> u64 {
    guard(0, || Ok(get(tex)?.texture.tail_size_in_bytes()))
}

#[no_mangle]
pub extern "C" fn xm2v_texture_release(tex: *mut Xm2vTexture) {
    release(tex);
}

#[no_mangle]
pub extern "C" fn xm2v_texture_gpu_resource_id(tex: *const Xm2vTexture) -> u64 {
    guard(0, || Ok(get(tex)?.texture.gpu_resource_id().to_bits()))
}

fn region_bytes(
    tex: &Xm2vTexture,
    [w, h, d]: [u64; 3],
    bytes_per_row: u64,
    bytes_per_image: u64,
) -> u64 {
    let format = u64::from(tex.texture.descriptor().pixel_format.as_raw());
    let info = tex
        .dev
        .device
        .texture_level_info(&TextureLevelQuery::plane_2d(format, w.max(1), h.max(1)));
    let pvrtc = (160..=167).contains(&format);
    let (across, rows) = match pvrtc {
        true => (info.blocks_across.max(2), info.blocks_down.max(2)),
        false => (info.blocks_across, info.blocks_down.max(1)),
    };
    let row = across * info.bytes_per_block;
    let pitch = if bytes_per_row == 0 || pvrtc {
        row
    } else {
        bytes_per_row
    };
    let image = pitch * (rows - 1) + row;
    let step = if bytes_per_image == 0 {
        pitch * rows
    } else {
        bytes_per_image
    };
    step * (d.max(1) - 1) + image
}

#[no_mangle]
pub extern "C" fn xm2v_texture_replace_region(
    tex: *const Xm2vTexture,
    x: u64,
    y: u64,
    z: u64,
    w: u64,
    h: u64,
    d: u64,
    mip_level: u64,
    slice: u64,
    bytes: *const c_void,
    bytes_per_row: u64,
    bytes_per_image: u64,
) -> bool {
    guard(false, || {
        let tex = get(tex)?;
        if bytes.is_null() {
            return Err("null bytes".to_string());
        }
        let total = region_bytes(tex, [w, h, d], bytes_per_row, bytes_per_image);
        let host = unsafe { HostBytes::from_raw(bytes.cast::<u8>(), total as usize) };
        let region = Region {
            origin: [x as u32, y as u32, z as u32],
            size: [w as u32, h as u32, d as u32],
        };
        tex.texture
            .replace_region(
                region,
                mip_level as u32,
                slice as u32,
                host,
                bytes_per_row,
                bytes_per_image,
            )
            .map_err(|e| format!("replace_region: {e:?}"))?;
        Ok(true)
    })
}

fn get_samples(
    tex: &Xm2vTexture,
    out: *mut u8,
    bytes_per_row: u64,
    [x, y, w, h]: [u64; 4],
    level: u64,
    slice: u64,
) -> Result<(), String> {
    if w == 0 || h == 0 {
        return Ok(());
    }
    let desc = tex.texture.descriptor();
    let (texel, option) = match desc.pixel_format {
        PixelFormat::Depth32FloatStencil8 => (4, BlitOption::DepthFromDepthStencil),
        format => {
            let raw = u64::from(format.as_raw());
            let info = tex
                .dev
                .device
                .texture_level_info(&TextureLevelQuery::plane_2d(raw, 1, 1));
            (info.bytes_per_block, BlitOption::None)
        }
    };
    let row = w * u64::from(desc.sample_count) * texel;
    let total = row * h;
    let blk = tex
        .dev
        .device
        .take_block(MemoryClass::Shared, total)
        .map_err(|e| format!("get_bytes: take_block: {e:?}"))?;
    let buf = tex
        .dev
        .device
        .new_buffer(blk.id, 0, total, None)
        .map_err(|e| format!("get_bytes: new_buffer: {e:?}"))?;
    let queue = tex.dev.readback_queue()?;
    let cb = queue
        .command_buffer()
        .map_err(|e| format!("get_bytes: command_buffer: {e:?}"))?;
    let mut enc = cb
        .blit_command_encoder()
        .map_err(|e| format!("get_bytes: blit_command_encoder: {e:?}"))?;
    enc.copy_from_texture_to_buffer_with_options(
        &tex.texture,
        TexturePlace {
            slice: slice as u32,
            level: level as u32,
            origin: [x as u32, y as u32, 0],
        },
        [w as u32, h as u32, 1],
        &buf,
        BufferLayout {
            offset: 0,
            bytes_per_row: row,
            bytes_per_image: total,
        },
        option,
    )
    .map_err(|e| format!("get_bytes: copy_from_texture_to_buffer: {e:?}"))?;
    enc.end_encoding();
    cb.commit()
        .map_err(|e| format!("get_bytes: commit: {e:?}"))?;
    let _ = cb.wait_until_completed();
    if cb.status() != CommandBufferStatus::Completed {
        return Err(format!(
            "get_bytes: sample readback ended {:?}",
            cb.status()
        ));
    }
    let src = buf
        .contents()
        .ok_or("get_bytes: sample buffer has no contents")?
        .as_ptr();
    let dst_pitch = if bytes_per_row == 0 {
        row
    } else {
        bytes_per_row
    };
    for r in 0..h {
        unsafe {
            std::ptr::copy(
                src.add((r * row) as usize),
                out.add((r * dst_pitch) as usize),
                row as usize,
            );
        }
    }
    drop(buf);
    drop(blk);
    Ok(())
}

#[no_mangle]
pub extern "C" fn xm2v_texture_get_bytes(
    tex: *const Xm2vTexture,
    out_bytes: *mut c_void,
    bytes_per_row: u64,
    bytes_per_image: u64,
    x: u64,
    y: u64,
    z: u64,
    w: u64,
    h: u64,
    d: u64,
    mip_level: u64,
    slice: u64,
) -> bool {
    guard(false, || {
        let tex = get(tex)?;
        if out_bytes.is_null() {
            return Err("null out_bytes".to_string());
        }
        if tex.texture.descriptor().sample_count > 1 {
            return get_samples(
                tex,
                out_bytes.cast::<u8>(),
                bytes_per_row,
                [x, y, w, h],
                mip_level,
                slice,
            )
            .map(|()| true);
        }
        let total = region_bytes(tex, [w, h, d], bytes_per_row, bytes_per_image);
        let dst = unsafe { std::slice::from_raw_parts_mut(out_bytes.cast::<u8>(), total as usize) };
        let region = Region {
            origin: [x as u32, y as u32, z as u32],
            size: [w as u32, h as u32, d as u32],
        };
        tex.texture
            .get_bytes(
                dst,
                bytes_per_row,
                bytes_per_image,
                region,
                mip_level as u32,
                slice as u32,
            )
            .map_err(|e| format!("get_bytes: {e:?}"))?;
        Ok(true)
    })
}

/* ---- Libraries & Functions ---- */

#[no_mangle]
pub extern "C" fn xm2v_library_new_with_data(
    _dev: *mut Xm2vDevice,
    bytes: *const c_void,
    len: usize,
) -> *mut Xm2vLibrary {
    guard(std::ptr::null_mut(), || {
        if bytes.is_null() || len == 0 {
            return Err("empty library data".to_string());
        }
        let slice = unsafe { std::slice::from_raw_parts(bytes.cast::<u8>(), len) };
        let lib = Library::parse(slice).map_err(|e| format!("Library::parse: {e:?}"))?;
        Ok(boxed(Xm2vLibrary::new(lib)))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_library_release(lib: *mut Xm2vLibrary) {
    release(lib);
}

#[no_mangle]
pub extern "C" fn xm2v_library_function_count(lib: *const Xm2vLibrary) -> usize {
    guard(0, || Ok(get(lib)?.fn_names.len()))
}

#[no_mangle]
pub extern "C" fn xm2v_library_function_name_at(
    lib: *const Xm2vLibrary,
    index: usize,
    out: *mut c_char,
    size: usize,
) -> usize {
    guard(0, || {
        let name = get(lib)?
            .fn_names
            .get(index)
            .ok_or_else(|| format!("function index {index} out of bounds"))?;
        Ok(copy_str(name, out, size))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_library_extern_function_count(lib: *const Xm2vLibrary) -> usize {
    guard(0, || Ok(get(lib)?.extern_names.len()))
}

#[no_mangle]
pub extern "C" fn xm2v_library_extern_function_name_at(
    lib: *const Xm2vLibrary,
    index: usize,
    out: *mut c_char,
    size: usize,
) -> usize {
    guard(0, || {
        let name = get(lib)?
            .extern_names
            .get(index)
            .ok_or_else(|| format!("extern function index {index} out of bounds"))?;
        Ok(copy_str(name, out, size))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_library_new_function(
    lib: *mut Xm2vLibrary,
    name: *const c_char,
) -> *mut Xm2vFunction {
    guard(std::ptr::null_mut(), || {
        let lib = get(lib)?;
        let name = cstr_opt(name).ok_or_else(|| "empty function name".to_string())?;
        let function = lib
            .library
            .function(&name)
            .map_err(|e| format!("new_function({name}): {e:?}"))?;
        Ok(boxed(Xm2vFunction {
            function,
            constants: FunctionConstantValues::defaults(),
            specialized: false,
            specialized_name: None,
            precompiled: false,
        }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_library_new_extern_function(
    lib: *mut Xm2vLibrary,
    name: *const c_char,
) -> *mut Xm2vFunction {
    xm2v_library_new_function(lib, name)
}

fn build_fcv(constants: *const Xm2vConstant, count: u32) -> Result<FunctionConstantValues, String> {
    let mut fcv = FunctionConstantValues::defaults();
    if count > 0 && !constants.is_null() {
        let slice = unsafe { std::slice::from_raw_parts(constants, count as usize) };
        for c in slice {
            let ty: DataType = raw_enum(c.data_type, "DataType")?;
            let bytes = if c.bytes.is_null() || c.length == 0 {
                Vec::new()
            } else {
                unsafe { std::slice::from_raw_parts(c.bytes.cast::<u8>(), c.length) }.to_vec()
            };
            let val = FunctionConstantValue::new(ty, bytes);
            if let Some(cname) = cstr_opt(c.name) {
                fcv = fcv.with_name(cname, val);
            } else {
                fcv = fcv.with_index(c.index, val);
            }
        }
    }
    Ok(fcv)
}

fn build_linked(
    public_fns: *const *mut Xm2vFunction,
    public_count: u32,
    private_fns: *const *mut Xm2vFunction,
    private_count: u32,
) -> Result<LinkedFunctions, String> {
    let mut linked = LinkedFunctions::new();
    if public_count > 0 && !public_fns.is_null() {
        let slice = unsafe { std::slice::from_raw_parts(public_fns, public_count as usize) };
        for &fp in slice {
            if !fp.is_null() {
                linked = linked.with_function(get(fp)?.linked_function());
            }
        }
    }
    if private_count > 0 && !private_fns.is_null() {
        let slice = unsafe { std::slice::from_raw_parts(private_fns, private_count as usize) };
        for &fp in slice {
            if !fp.is_null() {
                linked = linked.with_private_function(get(fp)?.linked_function());
            }
        }
    }
    Ok(linked)
}

fn constant_bytes(raw: u32) -> usize {
    match raw {
        3..=6 => (raw as usize - 2) * 4,
        16..=19 => (raw as usize - 15) * 2,
        29..=32 => (raw as usize - 28) * 4,
        33..=36 => (raw as usize - 32) * 4,
        37..=40 => (raw as usize - 36) * 2,
        41..=44 => (raw as usize - 40) * 2,
        45..=48 => raw as usize - 44,
        49..=52 => raw as usize - 48,
        53..=56 => raw as usize - 52,
        81..=84 => (raw as usize - 80) * 8,
        85..=88 => (raw as usize - 84) * 8,
        121..=124 => (raw as usize - 120) * 2,
        _ => 0,
    }
}

#[no_mangle]
pub extern "C" fn xm2v_library_new_function_specialized(
    lib: *mut Xm2vLibrary,
    name: *const c_char,
    constants: *const Xm2vConstant,
    count: u32,
) -> *mut Xm2vFunction {
    guard(std::ptr::null_mut(), || {
        let lib = get(lib)?;
        let name = cstr_opt(name).ok_or_else(|| "empty function name".to_string())?;
        let fcv = build_fcv(constants, count)?;
        let function = lib
            .library
            .function(&name)
            .map_err(|e| format!("new_function_specialized({name}): {e:?}"))?;
        Ok(boxed(Xm2vFunction {
            function,
            constants: fcv,
            specialized: true,
            specialized_name: None,
            precompiled: false,
        }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_library_new_function_specialized_zero_rest(
    lib: *mut Xm2vLibrary,
    name: *const c_char,
    constants: *const Xm2vConstant,
    count: u32,
) -> *mut Xm2vFunction {
    guard(std::ptr::null_mut(), || {
        let lib = get(lib)?;
        let name = cstr_opt(name).ok_or_else(|| "empty function name".to_string())?;
        let mut fcv = build_fcv(constants, count)?;
        let function = lib
            .library
            .function(&name)
            .map_err(|e| format!("new_function_specialized_zero_rest({name}): {e:?}"))?;
        let dict = function
            .function_constants_dictionary()
            .map_err(|e| format!("function_constants_dictionary({name}): {e:?}"))?;
        for (key, constant) in dict {
            if fcv.by_name.contains_key(&key) || fcv.by_index.contains_key(&constant.index()) {
                continue;
            }
            let ty = constant.data_type();
            let sz = constant_bytes(ty.as_raw());
            if sz > 0 {
                fcv.by_index.insert(
                    constant.index(),
                    FunctionConstantValue::new(ty, vec![0u8; sz]),
                );
            }
        }
        Ok(boxed(Xm2vFunction {
            function,
            constants: fcv,
            specialized: true,
            specialized_name: None,
            precompiled: false,
        }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_library_new_function_with_descriptor(
    lib: *mut Xm2vLibrary,
    name: *const c_char,
    specialized_name: *const c_char,
    constants: *const Xm2vConstant,
    count: u32,
    options: u64,
) -> *mut Xm2vFunction {
    guard(std::ptr::null_mut(), || {
        let lib = get(lib)?;
        let name = cstr_opt(name).ok_or_else(|| "empty function name".to_string())?;
        let function = lib
            .library
            .function(&name)
            .map_err(|e| format!("new_function_with_descriptor({name}): {e:?}"))?;
        let fcv = if count > 0 && !constants.is_null() {
            build_fcv(constants, count)?
        } else {
            FunctionConstantValues::defaults()
        };
        Ok(boxed(Xm2vFunction {
            function,
            constants: fcv,
            specialized: true,
            specialized_name: cstr_opt(specialized_name),
            precompiled: (options & 1) != 0,
        }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_function_release(f: *mut Xm2vFunction) {
    release(f);
}

#[no_mangle]
pub extern "C" fn xm2v_function_type(f: *const Xm2vFunction) -> u32 {
    guard(0, || Ok(get(f)?.metal_function_type()))
}

#[no_mangle]
pub extern "C" fn xm2v_function_new_argument_encoder(
    f: *mut Xm2vFunction,
    buffer_index: u32,
) -> *mut Xm2vArgumentEncoder {
    guard(std::ptr::null_mut(), || {
        let f = get(f)?;
        let layout = f
            .function
            .argument_buffer_layout(buffer_index, &f.constants, &Budget::standard())
            .map_err(|e| format!("argument_buffer_layout({buffer_index}): {e:?}"))?;
        Ok(boxed(Xm2vArgumentEncoder::new(Arc::new(layout))))
    })
}

/* ---- Argument Encoder ---- */

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_release(enc: *mut Xm2vArgumentEncoder) {
    release(enc);
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_encoded_length(enc: *const Xm2vArgumentEncoder) -> u64 {
    guard(0, || Ok(get(enc)?.encoded_length()))
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_alignment(enc: *const Xm2vArgumentEncoder) -> u64 {
    guard(1, || Ok(get(enc)?.alignment()))
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_set_argument_buffer(
    enc: *mut Xm2vArgumentEncoder,
    buf: *mut Xm2vBuffer,
    offset: u64,
) -> bool {
    guard(false, || {
        let b = if buf.is_null() { None } else { Some(get(buf)?) };
        get_mut(enc)?.set_argument_buffer(b, offset)?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_set_argument_buffer_array_element(
    enc: *mut Xm2vArgumentEncoder,
    buf: *mut Xm2vBuffer,
    start_offset: u64,
    array_element: u64,
) -> bool {
    guard(false, || {
        let b = if buf.is_null() { None } else { Some(get(buf)?) };
        get_mut(enc)?.set_argument_buffer_array_element(b, start_offset, array_element)?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_set_buffer(
    enc: *const Xm2vArgumentEncoder,
    buf: *mut Xm2vBuffer,
    offset: u64,
    index: u32,
) -> bool {
    guard(false, || {
        let b = if buf.is_null() { None } else { Some(get(buf)?) };
        get(enc)?.set_buffer(b, offset, index)?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_set_texture(
    enc: *const Xm2vArgumentEncoder,
    tex: *mut Xm2vTexture,
    index: u32,
) -> bool {
    guard(false, || {
        let t = if tex.is_null() { None } else { Some(get(tex)?) };
        get(enc)?.set_texture(t, index)?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_set_sampler(
    enc: *const Xm2vArgumentEncoder,
    samp: *mut Xm2vSampler,
    index: u32,
) -> bool {
    guard(false, || {
        let s = if samp.is_null() { None } else { Some(get(samp)?) };
        get(enc)?.set_sampler(s, index)?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_set_compute_pipeline(
    enc: *const Xm2vArgumentEncoder,
    pso: *mut Xm2vComputePipeline,
    index: u32,
) -> bool {
    guard(false, || {
        let p = if pso.is_null() { None } else { Some(get(pso)?) };
        get(enc)?.set_compute_pipeline(p, index)?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_set_render_pipeline(
    enc: *const Xm2vArgumentEncoder,
    pso: *mut Xm2vRenderPipeline,
    index: u32,
) -> bool {
    guard(false, || {
        let p = if pso.is_null() { None } else { Some(get(pso)?) };
        get(enc)?.set_render_pipeline(p, index)?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_constant_data(
    enc: *const Xm2vArgumentEncoder,
    index: u32,
) -> *mut c_void {
    guard(std::ptr::null_mut(), || {
        let ptr = get(enc)?.constant_data(index)?;
        Ok(ptr.as_ptr().cast::<c_void>())
    })
}

#[no_mangle]
pub extern "C" fn xm2v_argument_encoder_new_nested(
    enc: *const Xm2vArgumentEncoder,
    index: u32,
) -> *mut Xm2vArgumentEncoder {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(get(enc)?.new_nested(index)?))
    })
}

/* ---- Pipelines & States ---- */

#[no_mangle]
pub extern "C" fn xm2v_compute_pipeline_new(
    dev: *mut Xm2vDevice,
    f: *mut Xm2vFunction,
) -> *mut Xm2vComputePipeline {
    xm2v_compute_pipeline_new_reflected(
        dev,
        f,
        std::ptr::null(),
        0,
        std::ptr::null(),
        0,
        0,
        std::ptr::null_mut(),
    )
}

#[no_mangle]
pub extern "C" fn xm2v_compute_pipeline_new_with_linked(
    dev: *mut Xm2vDevice,
    f: *mut Xm2vFunction,
    linked_fns: *const *mut Xm2vFunction,
    linked_count: u32,
    private_fns: *const *mut Xm2vFunction,
    private_count: u32,
) -> *mut Xm2vComputePipeline {
    xm2v_compute_pipeline_new_reflected(
        dev,
        f,
        linked_fns,
        linked_count,
        private_fns,
        private_count,
        0,
        std::ptr::null_mut(),
    )
}

fn hash_xm2v_function(sha: &mut Sha256, f: &Xm2vFunction) {
    sha.update(f.function.library_content_hash());
    sha.update_u32(f.function.index());
    sha.update_str(f.function.info().name);
    sha.update(&[f.specialized as u8, f.precompiled as u8]);
    if let Some(ref s) = f.specialized_name {
        sha.update(&[1]);
        sha.update_str(s);
    } else {
        sha.update(&[0]);
    }
    sha.update_u32(f.constants.by_index.len() as u32);
    for (&idx, val) in &f.constants.by_index {
        sha.update_u32(idx);
        sha.update_u32(val.ty.as_raw());
        sha.update_u32(val.bytes.len() as u32);
        sha.update(&val.bytes);
    }
    sha.update_u32(f.constants.by_name.len() as u32);
    for (name, val) in &f.constants.by_name {
        sha.update_str(name);
        sha.update_u32(val.ty.as_raw());
        sha.update_u32(val.bytes.len() as u32);
        sha.update(&val.bytes);
    }
}

fn hash_fn_list(sha: &mut Sha256, ptr: *const *mut Xm2vFunction, count: u32) {
    sha.update_u32(count);
    if count > 0 && !ptr.is_null() {
        let slice = unsafe { std::slice::from_raw_parts(ptr, count as usize) };
        for &fp in slice {
            if let Ok(f) = get(fp) {
                sha.update(&[1]);
                hash_xm2v_function(sha, f);
            } else {
                sha.update(&[0]);
            }
        }
    }
}

#[no_mangle]
pub extern "C" fn xm2v_compute_pipeline_new_reflected(
    dev: *mut Xm2vDevice,
    f: *mut Xm2vFunction,
    linked_fns: *const *mut Xm2vFunction,
    linked_count: u32,
    private_fns: *const *mut Xm2vFunction,
    private_count: u32,
    options: u64,
    reflection: *mut *mut c_char,
) -> *mut Xm2vComputePipeline {
    if !reflection.is_null() {
        unsafe { *reflection = std::ptr::null_mut() };
    }
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        let f = get(f)?;
        let linked = build_linked(linked_fns, linked_count, private_fns, private_count)?;
        let fd = if linked.is_empty() {
            f.function_descriptor()
        } else {
            f.function_descriptor().with_linked(linked)
        };
        let cpd = ComputePipelineDescriptor::new(StageSource::Function(fd));
        let pso = Arc::new(
            dev.device
                .new_compute_pipeline_state(&cpd, |samplers| dev.number_pipeline_samplers(samplers))
                .map_err(|e| format!("compute pipeline: {e:?}"))?,
        );
        dev.finish_pool.submit_compute(&pso);
        if options != 0 && !reflection.is_null() {
            let mut sha = Sha256::new();
            sha.update(b"xm2v-refl-c1\0");
            hash_xm2v_function(&mut sha, f);
            hash_fn_list(&mut sha, linked_fns, linked_count);
            hash_fn_list(&mut sha, private_fns, private_count);
            let key = sha.finalize();
            if let Some(j) = dev.refl_cache.get_or_compute(key, || {
                let r = cpd.reflection(&Budget::standard()).ok()?;
                let mut j = String::from("{\"bindings\":");
                refl::json_bindings(&mut j, r.bindings());
                j.push('}');
                Some(j)
            }) {
                unsafe { *reflection = malloc_str(&j) };
            }
        }
        Ok(boxed(Xm2vComputePipeline { pso }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_string_free(s: *mut c_char) {
    if !s.is_null() {
        unsafe { libc::free(s.cast()) };
    }
}

#[no_mangle]
pub extern "C" fn xm2v_compute_pipeline_release(pso: *mut Xm2vComputePipeline) {
    release(pso);
}

#[no_mangle]
pub extern "C" fn xm2v_compute_pipeline_max_threads(pso: *const Xm2vComputePipeline) -> u64 {
    guard(0, || {
        Ok(u64::from(get(pso)?.pso.max_total_threads_per_threadgroup()))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_pipeline_thread_width(pso: *const Xm2vComputePipeline) -> u64 {
    guard(0, || Ok(u64::from(get(pso)?.pso.thread_execution_width())))
}

#[no_mangle]
pub extern "C" fn xm2v_compute_pipeline_static_tg_mem(pso: *const Xm2vComputePipeline) -> u64 {
    guard(0, || {
        Ok(u64::from(get(pso)?.pso.static_threadgroup_memory_length()))
    })
}

fn render_descriptor(d: &Xm2vRenderPipelineDesc) -> Result<RenderPipelineDescriptor, String> {
    let vfn = get(d.vertex_function)?;
    let vlinked = build_linked(
        d.vertex_linked_functions,
        d.vertex_linked_function_count,
        d.vertex_private_linked_functions,
        d.vertex_private_linked_function_count,
    )?;
    let vfd = if vlinked.is_empty() {
        vfn.function_descriptor()
    } else {
        vfn.function_descriptor().with_linked(vlinked)
    };
    let mut rpd = RenderPipelineDescriptor::new(StageSource::Function(vfd));
    if !d.fragment_function.is_null() {
        let ffn = get(d.fragment_function)?;
        let flinked = build_linked(
            d.fragment_linked_functions,
            d.fragment_linked_function_count,
            d.fragment_private_linked_functions,
            d.fragment_private_linked_function_count,
        )?;
        let ffd = if flinked.is_empty() {
            ffn.function_descriptor()
        } else {
            ffn.function_descriptor().with_linked(flinked)
        };
        rpd.fragment = Some(StageSource::Function(ffd));
    }
    let count = (d.color_attachment_count as usize).min(8);
    for i in 0..count {
        let ca = &d.color_attachments[i];
        if ca.pixel_format == 0 {
            continue;
        }
        let pf: PixelFormat = raw_enum(ca.pixel_format, "PixelFormat")?;
        let mut cad = ColorAttachmentDescriptor::new(pf);
        cad.blending_enabled = ca.blending_enabled;
        if ca.blending_enabled {
            cad.rgb_blend_operation = raw_enum::<BlendOperation>(ca.rgb_blend_op, "BlendOp")?;
            cad.alpha_blend_operation = raw_enum::<BlendOperation>(ca.alpha_blend_op, "BlendOp")?;
            cad.source_rgb_blend_factor =
                raw_enum::<BlendFactor>(ca.src_rgb_blend, "BlendFactor")?;
            cad.destination_rgb_blend_factor =
                raw_enum::<BlendFactor>(ca.dst_rgb_blend, "BlendFactor")?;
            cad.source_alpha_blend_factor =
                raw_enum::<BlendFactor>(ca.src_alpha_blend, "BlendFactor")?;
            cad.destination_alpha_blend_factor =
                raw_enum::<BlendFactor>(ca.dst_alpha_blend, "BlendFactor")?;
        }
        cad.write_mask = raw_enum::<ColorWriteMask>(ca.write_mask, "ColorWriteMask")?;
        rpd.color_attachments[i] = Some(cad);
    }
    if d.depth_attachment_pixel_format != 0 {
        rpd.depth_format = Some(raw_enum(d.depth_attachment_pixel_format, "DepthFormat")?);
    }
    if d.stencil_attachment_pixel_format != 0 {
        rpd.stencil_format = Some(raw_enum(
            d.stencil_attachment_pixel_format,
            "StencilFormat",
        )?);
    }
    if d.sample_count > 1 {
        rpd.raster_sample_count = d.sample_count as u32;
    }
    rpd.alpha_to_coverage = d.alpha_to_coverage;
    rpd.alpha_to_one = d.alpha_to_one;
    rpd.rasterization_enabled = d.rasterization_enabled;
    rpd.input_primitive_topology = raw_enum::<PrimitiveTopologyClass>(
        d.input_primitive_topology,
        "PrimitiveTopologyClass",
    )?;
    if (d.vertex_attribute_count > 0 && !d.vertex_attributes.is_null())
        || (d.vertex_layout_count > 0 && !d.vertex_layouts.is_null())
    {
        let mut vd = VertexDescriptor::new();
        if d.vertex_attribute_count > 0 && !d.vertex_attributes.is_null() {
            let attrs = unsafe {
                std::slice::from_raw_parts(d.vertex_attributes, d.vertex_attribute_count as usize)
            };
            for a in attrs {
                let fmt: VertexFormat = raw_enum(a.format, "VertexFormat")?;
                vd.attributes.insert(
                    a.index,
                    VertexAttributeDescriptor::new(fmt, a.offset, a.buffer_index),
                );
            }
        }
        if d.vertex_layout_count > 0 && !d.vertex_layouts.is_null() {
            let layouts = unsafe {
                std::slice::from_raw_parts(d.vertex_layouts, d.vertex_layout_count as usize)
            };
            for l in layouts {
                let stride = if l.dynamic_stride {
                    None
                } else {
                    Some(l.stride as u32)
                };
                let mut ld = VertexBufferLayoutDescriptor::new(stride);
                ld.step_function =
                    raw_enum::<VertexStepFunction>(l.step_function, "VertexStepFunction")?;
                ld.step_rate = l.step_rate;
                vd.layouts.insert(l.index, ld);
            }
        }
        rpd.vertex_descriptor = Some(vd);
    }
    Ok(rpd)
}

#[no_mangle]
pub extern "C" fn xm2v_render_pipeline_new(
    dev: *mut Xm2vDevice,
    desc: *const Xm2vRenderPipelineDesc,
) -> *mut Xm2vRenderPipeline {
    xm2v_render_pipeline_new_reflected(dev, desc, 0, std::ptr::null_mut())
}

#[no_mangle]
pub extern "C" fn xm2v_render_pipeline_new_reflected(
    dev: *mut Xm2vDevice,
    desc: *const Xm2vRenderPipelineDesc,
    options: u64,
    reflection: *mut *mut c_char,
) -> *mut Xm2vRenderPipeline {
    if !reflection.is_null() {
        unsafe { *reflection = std::ptr::null_mut() };
    }
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        let d = get(desc)?;
        let rpd = render_descriptor(d)?;
        let pso = Arc::new(
            dev.device
                .new_render_pipeline_state(&rpd, |samplers| dev.number_pipeline_samplers(samplers))
                .map_err(|e| format!("render pipeline: {e:?}"))?,
        );
        dev.finish_pool.submit_render(&pso);
        if options != 0 && !reflection.is_null() {
            let mut sha = Sha256::new();
            sha.update(b"xm2v-refl-r1\0");
            if let Ok(vfn) = get(d.vertex_function) {
                hash_xm2v_function(&mut sha, vfn);
            }
            hash_fn_list(&mut sha, d.vertex_linked_functions, d.vertex_linked_function_count);
            hash_fn_list(
                &mut sha,
                d.vertex_private_linked_functions,
                d.vertex_private_linked_function_count,
            );
            if !d.fragment_function.is_null() {
                if let Ok(ffn) = get(d.fragment_function) {
                    sha.update(&[1]);
                    hash_xm2v_function(&mut sha, ffn);
                }
            } else {
                sha.update(&[0]);
            }
            hash_fn_list(&mut sha, d.fragment_linked_functions, d.fragment_linked_function_count);
            hash_fn_list(
                &mut sha,
                d.fragment_private_linked_functions,
                d.fragment_private_linked_function_count,
            );
            sha.update_u32(d.vertex_attribute_count);
            if d.vertex_attribute_count > 0 && !d.vertex_attributes.is_null() {
                let attrs = unsafe {
                    std::slice::from_raw_parts(
                        d.vertex_attributes,
                        d.vertex_attribute_count as usize,
                    )
                };
                for a in attrs {
                    sha.update_u32(a.index);
                    sha.update_u64(a.format);
                    sha.update_u32(a.offset);
                    sha.update_u32(a.buffer_index);
                }
            }
            sha.update_u32(d.vertex_layout_count);
            if d.vertex_layout_count > 0 && !d.vertex_layouts.is_null() {
                let layouts = unsafe {
                    std::slice::from_raw_parts(d.vertex_layouts, d.vertex_layout_count as usize)
                };
                for l in layouts {
                    sha.update_u32(l.index);
                    sha.update_u64(l.stride);
                    sha.update_u64(l.step_function);
                    sha.update_u32(l.step_rate);
                    sha.update(&[l.dynamic_stride as u8]);
                }
            }
            let key = sha.finalize();
            if let Some(j) = dev.refl_cache.get_or_compute(key, || {
                let r = rpd.reflection(&Budget::standard()).ok()?;
                let mut j = String::from("{\"vertex\":");
                refl::json_bindings(&mut j, r.vertex_bindings());
                j.push_str(",\"fragment\":");
                refl::json_bindings(&mut j, r.fragment_bindings());
                j.push('}');
                Some(j)
            }) {
                unsafe { *reflection = malloc_str(&j) };
            }
        }
        Ok(boxed(Xm2vRenderPipeline { pso }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_pipeline_release(pso: *mut Xm2vRenderPipeline) {
    release(pso);
}

fn tile_descriptor(d: &Xm2vTilePipelineDesc) -> Result<TileRenderPipelineDescriptor, String> {
    let f = get(d.tile_function)?;
    let linked = build_linked(
        d.linked_functions,
        d.linked_function_count,
        d.private_linked_functions,
        d.private_linked_function_count,
    )?;
    let fd = if linked.is_empty() {
        f.function_descriptor()
    } else {
        f.function_descriptor().with_linked(linked)
    };
    let mut tpd = TileRenderPipelineDescriptor::new(StageSource::Function(fd));
    for (format, &raw) in tpd.color_attachment_formats.iter_mut().zip(&d.color_pixel_formats) {
        if raw != 0 {
            *format = Some(raw_enum::<PixelFormat>(raw, "PixelFormat")?);
        }
    }
    tpd.raster_sample_count = narrow(d.sample_count, "rasterSampleCount")?;
    tpd.threadgroup_size_matches_tile_size = d.threadgroup_size_matches_tile_size;
    if d.max_total_threads_per_threadgroup != 0 {
        tpd.max_total_threads_per_threadgroup = Some(narrow(
            d.max_total_threads_per_threadgroup,
            "maxTotalThreadsPerThreadgroup",
        )?);
    }
    tpd.max_call_stack_depth = narrow(d.max_call_stack_depth, "maxCallStackDepth")?;
    let required = d.required_threads_per_threadgroup;
    if required != [0; 3] {
        let what = "requiredThreadsPerThreadgroup";
        tpd.required_threads_per_threadgroup = Some([
            narrow(required[0], what)?,
            narrow(required[1], what)?,
            narrow(required[2], what)?,
        ]);
    }
    Ok(tpd)
}

#[no_mangle]
pub extern "C" fn xm2v_tile_pipeline_new_reflected(
    dev: *mut Xm2vDevice,
    desc: *const Xm2vTilePipelineDesc,
    options: u64,
    reflection: *mut *mut c_char,
) -> *mut Xm2vTilePipeline {
    if !reflection.is_null() {
        unsafe { *reflection = std::ptr::null_mut() };
    }
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        let d = get(desc)?;
        let tpd = tile_descriptor(d).map_err(|e| format!("tile pipeline: {e}"))?;
        let pso = Arc::new(
            dev.device
                .new_tile_render_pipeline_state(&tpd, |samplers| {
                    dev.number_pipeline_samplers(samplers)
                })
                .map_err(|e| format!("tile pipeline: {e:?}"))?,
        );
        dev.finish_pool.submit_tile(&pso);
        if options != 0 && !reflection.is_null() {
            let mut sha = Sha256::new();
            sha.update(b"xm2v-refl-t1\0");
            hash_xm2v_function(&mut sha, get(d.tile_function)?);
            hash_fn_list(&mut sha, d.linked_functions, d.linked_function_count);
            hash_fn_list(
                &mut sha,
                d.private_linked_functions,
                d.private_linked_function_count,
            );
            sha.update_u64(d.max_call_stack_depth);
            let key = sha.finalize();
            if let Some(j) = dev.refl_cache.get_or_compute(key, || {
                match tpd.reflection(&Budget::standard()) {
                    Ok(r) => {
                        let mut j = String::from("{\"tile\":");
                        refl::json_bindings(&mut j, r.tile_bindings());
                        j.push('}');
                        Some(j)
                    }
                    // The pipeline runs without one, so only the reflection is missing: say which.
                    Err(e) => {
                        stderr_line(&format!("xm2v: tile pipeline reflection refused: {e:?}"));
                        None
                    }
                }
            }) {
                unsafe { *reflection = malloc_str(&j) };
            }
        }
        Ok(boxed(Xm2vTilePipeline { pso }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_tile_pipeline_release(pso: *mut Xm2vTilePipeline) {
    release(pso);
}

#[no_mangle]
pub extern "C" fn xm2v_tile_pipeline_max_threads(pso: *const Xm2vTilePipeline) -> u64 {
    guard(0, || {
        Ok(u64::from(get(pso)?.pso.max_total_threads_per_threadgroup()))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_tile_pipeline_matches_tile_size(pso: *const Xm2vTilePipeline) -> bool {
    guard(false, || Ok(get(pso)?.pso.threadgroup_size_matches_tile_size()))
}

#[no_mangle]
pub extern "C" fn xm2v_tile_pipeline_required_threads(
    pso: *const Xm2vTilePipeline,
    out: *mut [u64; 3],
) {
    guard((), || {
        *get_mut(out)? = get(pso)?.pso.required_threads_per_threadgroup().map(u64::from);
        Ok(())
    })
}

#[no_mangle]
pub extern "C" fn xm2v_tile_pipeline_imageblock_sample_length(
    pso: *const Xm2vTilePipeline,
) -> u64 {
    guard(0, || {
        get(pso)?
            .pso
            .imageblock_sample_length()
            .map(u64::from)
            .map_err(|e| format!("imageblock_sample_length: {e:?}"))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_tile_pipeline_imageblock_memory_length(
    pso: *const Xm2vTilePipeline,
    width: u64,
    height: u64,
    depth: u64,
) -> u64 {
    guard(0, || {
        let what = "imageblockMemoryLengthForDimensions: side";
        let dimensions = [narrow(width, what)?, narrow(height, what)?, narrow(depth, what)?];
        get(pso)?
            .pso
            .imageblock_memory_length_for_dimensions(dimensions)
            .map_err(|e| format!("imageblock_memory_length_for_dimensions: {e:?}"))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_sampler_new(
    dev: *mut Xm2vDevice,
    desc: *const Xm2vSamplerDesc,
) -> *mut Xm2vSampler {
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        let d = get(desc)?;
        let mut sd = SamplerDescriptor::default();
        sd.min_filter = raw_enum::<SamplerMinMagFilter>(d.min_filter, "MinFilter")?;
        sd.mag_filter = raw_enum::<SamplerMinMagFilter>(d.mag_filter, "MagFilter")?;
        sd.mip_filter = raw_enum::<SamplerMipFilter>(d.mip_filter, "MipFilter")?;
        sd.s_address_mode = raw_enum::<SamplerAddressMode>(d.s_address_mode, "SAddressMode")?;
        sd.t_address_mode = raw_enum::<SamplerAddressMode>(d.t_address_mode, "TAddressMode")?;
        sd.r_address_mode = raw_enum::<SamplerAddressMode>(d.r_address_mode, "RAddressMode")?;
        sd.max_anisotropy = d.max_anisotropy.max(1) as u32;
        sd.compare_function = raw_enum::<CompareFunction>(d.compare_function, "CompareFunction")?;
        sd.lod_min_clamp = d.lod_min_clamp;
        sd.lod_max_clamp = d.lod_max_clamp;
        sd.normalized_coordinates = d.normalized_coordinates;
        // Metal takes any raw value: 3, which has no name, is transparent black
        sd.border_color = match d.border_color & 3 {
            1 => SamplerBorderColor::OpaqueBlack,
            2 => SamplerBorderColor::OpaqueWhite,
            _ => SamplerBorderColor::TransparentBlack,
        };
        let idx = dev.alloc_sampler_index()?;
        match dev.device.new_sampler_state(&sd, idx) {
            Ok(sampler) => Ok(boxed(Xm2vSampler {
                dev: Arc::clone(dev),
                sampler,
                index: idx,
            })),
            Err(e) => {
                dev.release_sampler_index(idx);
                Err(format!("new_sampler_state: {e:?}"))
            }
        }
    })
}

#[no_mangle]
pub extern "C" fn xm2v_sampler_release(s: *mut Xm2vSampler) {
    release(s);
}

#[no_mangle]
pub extern "C" fn xm2v_sampler_gpu_resource_id(s: *const Xm2vSampler) -> u64 {
    guard(0, || Ok(get(s)?.sampler.gpu_resource_id().to_bits()))
}

#[no_mangle]
pub extern "C" fn xm2v_depth_stencil_new(
    dev: *mut Xm2vDevice,
    desc: *const Xm2vDepthStencilDesc,
) -> *mut DepthStencilState {
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        let d = get(desc)?;
        let mut dsd = DepthStencilDescriptor::default();
        dsd.depth_compare_function =
            raw_enum::<CompareFunction>(d.depth_compare_function, "CompareFunction")?;
        dsd.depth_write_enabled = d.depth_write_enabled;
        let map_stencil = |s: &Xm2vStencilDesc| -> Result<StencilDescriptor, String> {
            let mut sd = StencilDescriptor::default();
            if !s.enabled {
                return Ok(sd);
            }
            sd.stencil_compare_function = raw_enum::<CompareFunction>(
                s.stencil_compare_function,
                "StencilCompareFunction",
            )?;
            sd.stencil_failure_operation =
                raw_enum::<StencilOperation>(s.stencil_failure_operation, "StencilFailureOp")?;
            sd.depth_failure_operation =
                raw_enum::<StencilOperation>(s.depth_failure_operation, "DepthFailureOp")?;
            sd.depth_stencil_pass_operation = raw_enum::<StencilOperation>(
                s.depth_stencil_pass_operation,
                "DepthStencilPassOp",
            )?;
            sd.read_mask = s.read_mask;
            sd.write_mask = s.write_mask;
            Ok(sd)
        };
        dsd.front_face_stencil = map_stencil(&d.front_face_stencil)?;
        dsd.back_face_stencil = map_stencil(&d.back_face_stencil)?;
        Ok(boxed(dev.device.new_depth_stencil_state(&dsd)))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_depth_stencil_release(ds: *mut DepthStencilState) {
    release(ds);
}

/* ---- Queue & CommandBuffer ---- */

#[no_mangle]
pub extern "C" fn xm2v_queue_new(dev: *mut Xm2vDevice) -> *mut Xm2vQueue {
    guard(std::ptr::null_mut(), || {
        let dev = &get(dev)?.inner;
        let queue = dev
            .device
            .new_command_queue(64)
            .map_err(|e| format!("new_command_queue: {e:?}"))?;
        Ok(boxed(Xm2vQueue {
            dev: Arc::clone(dev),
            queue,
        }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_queue_release(q: *mut Xm2vQueue) {
    release(q);
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_new(q: *mut Xm2vQueue) -> *mut Xm2vCommandBuffer {
    guard(std::ptr::null_mut(), || {
        let q = get(q)?;
        let cb = q
            .queue
            .command_buffer()
            .map_err(|e| format!("command_buffer: {e:?}"))?;
        let cb_gen = q.dev.begin_cb();
        Ok(boxed(Xm2vCommandBuffer {
            dev: Arc::clone(&q.dev),
            cb,
            cb_gen,
            committed: AtomicBool::new(false),
            completion: CompletionLatch::new(),
        }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_release(cb: *mut Xm2vCommandBuffer) {
    release(cb);
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_commit(cb: *mut Xm2vCommandBuffer) -> bool {
    guard(false, || {
        let cb = get(cb)?;
        let latch = Arc::clone(&cb.completion);
        let dev = Arc::clone(&cb.dev);
        let cb_gen = cb.cb_gen;
        let handler_ok = cb
            .cb
            .add_completed_handler(move |_| {
                latch.signal();
                dev.finish_cb(cb_gen);
            })
            .is_ok();
        if handler_ok {
            cb.committed.store(true, Ordering::Release);
        }
        if let Err(e) = cb.cb.commit() {
            if handler_ok {
                cb.committed.store(false, Ordering::Release);
            }
            return Err(format!("commit: {e:?}"));
        }
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_wait_until_completed(
    cb: *mut Xm2vCommandBuffer,
    timeout_ms: u64,
) -> bool {
    guard(false, || {
        let cb = get(cb)?;
        if timeout_ms == 0 {
            let _ = cb.cb.wait_until_completed();
        } else if !matches!(
            cb.cb.status(),
            CommandBufferStatus::Completed | CommandBufferStatus::Error
        ) {
            cb.completion
                .wait_timeout(Duration::from_millis(timeout_ms));
        }
        Ok(cb.cb.status() == CommandBufferStatus::Completed)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_status(cb: *const Xm2vCommandBuffer) -> u32 {
    guard(5, || {
        Ok(match get(cb)?.cb.status() {
            CommandBufferStatus::NotEnqueued => 0,
            CommandBufferStatus::Enqueued => 1,
            CommandBufferStatus::Committed => 2,
            CommandBufferStatus::Scheduled => 3,
            CommandBufferStatus::Completed => 4,
            CommandBufferStatus::Error => 5,
        })
    })
}

/// The command buffer's times (`kernelStartTime`, `kernelEndTime`, `GPUStartTime`, `GPUEndTime`) in
/// nanoseconds of the runtime's host clock (`CLOCK_MONOTONIC_RAW` on macOS), 0 for one not known yet.
#[no_mangle]
pub extern "C" fn xm2v_command_buffer_times(cb: *const Xm2vCommandBuffer, out: *mut [u64; 4]) -> bool {
    guard(false, || {
        let cb = &get(cb)?.cb;
        let out = unsafe { out.as_mut() }.ok_or("null out")?;
        *out = [
            cb.kernel_start_time(),
            cb.kernel_end_time(),
            cb.gpu_start_time(),
            cb.gpu_end_time(),
        ];
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_error(
    cb: *const Xm2vCommandBuffer,
    out: *mut c_char,
    size: usize,
) -> usize {
    guard(0, || {
        let cb = get(cb)?;
        let Some(err) = cb.cb.error() else {
            return Ok(0);
        };
        let msg = if let Some(loss) = cb.dev.device.loss() {
            format!("{err:?} (device loss: {loss:?})")
        } else {
            format!("{err:?}")
        };
        Ok(copy_str(&msg, out, size))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_encode_signal_event(
    cb: *mut Xm2vCommandBuffer,
    ev: *mut Event,
    value: u64,
) -> bool {
    guard(false, || {
        get(cb)?
            .cb
            .encode_signal_event(get(ev)?, value)
            .map_err(|e| format!("encode_signal_event: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_encode_signal_event_scheduled(
    cb: *mut Xm2vCommandBuffer,
    ev: *mut Event,
    value: u64,
) -> bool {
    xm2v_command_buffer_encode_signal_event(cb, ev, value)
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_encode_wait_event(
    cb: *mut Xm2vCommandBuffer,
    ev: *mut Event,
    value: u64,
) -> bool {
    guard(false, || {
        get(cb)?
            .cb
            .encode_wait_for_event(get(ev)?, value)
            .map_err(|e| format!("encode_wait_for_event: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_encode_signal_shared_event(
    cb: *mut Xm2vCommandBuffer,
    ev: *mut SharedEvent,
    value: u64,
) -> bool {
    guard(false, || {
        get(cb)?
            .cb
            .encode_signal_event(get(ev)?.as_event(), value)
            .map_err(|e| format!("encode_signal_shared_event: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_encode_signal_shared_event_scheduled(
    cb: *mut Xm2vCommandBuffer,
    ev: *mut SharedEvent,
    value: u64,
) -> bool {
    guard(false, || {
        let ev = get(ev)?.clone();
        get(cb)?
            .cb
            .add_scheduled_handler(move |_| {
                ev.set_signaled_value(value);
            })
            .map_err(|e| format!("encode_signal_shared_event_scheduled: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_command_buffer_encode_wait_shared_event(
    cb: *mut Xm2vCommandBuffer,
    ev: *mut SharedEvent,
    value: u64,
) -> bool {
    guard(false, || {
        get(cb)?
            .cb
            .encode_wait_for_event(get(ev)?.as_event(), value)
            .map_err(|e| format!("encode_wait_shared_event: {e:?}"))?;
        Ok(true)
    })
}

/* ---- Compute Encoder ---- */

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_new(
    cb: *mut Xm2vCommandBuffer,
) -> *mut ComputeCommandEncoder {
    guard(std::ptr::null_mut(), || {
        let enc = get(cb)?
            .cb
            .compute_command_encoder(DispatchType::Serial)
            .map_err(|e| format!("compute_command_encoder: {e:?}"))?;
        Ok(boxed(enc))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_set_pipeline(
    enc: *mut ComputeCommandEncoder,
    pso: *mut Xm2vComputePipeline,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .set_compute_pipeline_state(&get(pso)?.pso)
            .map_err(|e| format!("set_compute_pipeline_state: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_set_buffer(
    enc: *mut ComputeCommandEncoder,
    buf: *mut Xm2vBuffer,
    offset: u64,
    index: u32,
) -> bool {
    guard(false, || {
        let b = if buf.is_null() {
            None
        } else {
            Some(&get(buf)?.buffer)
        };
        get_mut(enc)?
            .set_buffer(b, offset, index)
            .map_err(|e| format!("set_buffer: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_set_bytes(
    enc: *mut ComputeCommandEncoder,
    bytes: *const c_void,
    len: usize,
    index: u32,
) -> bool {
    guard(false, || {
        let slice = if bytes.is_null() || len == 0 {
            &[]
        } else {
            unsafe { std::slice::from_raw_parts(bytes.cast::<u8>(), len) }
        };
        get_mut(enc)?
            .set_bytes(slice, index)
            .map_err(|e| format!("set_bytes: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_set_texture(
    enc: *mut ComputeCommandEncoder,
    tex: *mut Xm2vTexture,
    index: u32,
) -> bool {
    guard(false, || {
        let t = if tex.is_null() {
            None
        } else {
            Some(&get(tex)?.texture)
        };
        get_mut(enc)?
            .set_texture(t, index)
            .map_err(|e| format!("set_texture: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_set_sampler(
    enc: *mut ComputeCommandEncoder,
    samp: *mut Xm2vSampler,
    index: u32,
) -> bool {
    guard(false, || {
        let s = if samp.is_null() {
            None
        } else {
            Some(&get(samp)?.sampler)
        };
        get_mut(enc)?
            .set_sampler_state(s, index)
            .map_err(|e| format!("set_sampler_state: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_set_sampler_lod(
    enc: *mut ComputeCommandEncoder,
    samp: *mut Xm2vSampler,
    lod_min: f32,
    lod_max: f32,
    index: u32,
) -> bool {
    guard(false, || {
        let s = if samp.is_null() {
            None
        } else {
            Some(&get(samp)?.sampler)
        };
        get_mut(enc)?
            .set_sampler_state_with_lod_clamps(s, lod_min, lod_max, index)
            .map_err(|e| format!("set_sampler_lod: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_set_stage_in_region(
    enc: *mut ComputeCommandEncoder,
    origin: *const [u32; 3],
    size: *const [u32; 3],
) -> bool {
    guard(false, || {
        get_mut(enc)?.set_stage_in_region(Region {
            origin: *get(origin)?,
            size: *get(size)?,
        });
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_set_threadgroup_memory_length(
    enc: *mut ComputeCommandEncoder,
    length: u32,
    index: u32,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .set_threadgroup_memory_length(length, index)
            .map_err(|e| format!("set_threadgroup_memory_length: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_use_buffer(
    enc: *mut ComputeCommandEncoder,
    buf: *mut Xm2vBuffer,
    usage: u64,
) -> bool {
    guard(false, || {
        let u = raw_resource_usage(usage)?;
        get_mut(enc)?
            .use_resource(Resource::Buffer(&get(buf)?.buffer), u)
            .map_err(|e| format!("compute use_buffer: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_use_texture(
    enc: *mut ComputeCommandEncoder,
    tex: *mut Xm2vTexture,
    usage: u64,
) -> bool {
    guard(false, || {
        let u = raw_resource_usage(usage)?;
        get_mut(enc)?
            .use_resource(Resource::Texture(&get(tex)?.texture), u)
            .map_err(|e| format!("compute use_texture: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_dispatch_threadgroups(
    enc: *mut ComputeCommandEncoder,
    gx: u64,
    gy: u64,
    gz: u64,
    tx: u64,
    ty: u64,
    tz: u64,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .dispatch_threadgroups(
                [gx as u32, gy as u32, gz as u32],
                [tx as u32, ty as u32, tz as u32],
            )
            .map_err(|e| format!("dispatch_threadgroups: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_dispatch_threadgroups_indirect(
    enc: *mut ComputeCommandEncoder,
    indirect: *mut Xm2vBuffer,
    indirect_offset: u64,
    tx: u64,
    ty: u64,
    tz: u64,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .dispatch_threadgroups_with_indirect_buffer(
                &get(indirect)?.buffer,
                indirect_offset,
                [tx as u32, ty as u32, tz as u32],
            )
            .map_err(|e| format!("dispatch_threadgroups_indirect: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_dispatch_threads(
    enc: *mut ComputeCommandEncoder,
    gx: u64,
    gy: u64,
    gz: u64,
    tx: u64,
    ty: u64,
    tz: u64,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .dispatch_threads(
                [gx as u32, gy as u32, gz as u32],
                [tx as u32, ty as u32, tz as u32],
            )
            .map_err(|e| format!("dispatch_threads: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_update_fence(
    enc: *mut ComputeCommandEncoder,
    fence: *mut Fence,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .update_fence(get(fence)?)
            .map_err(|e| format!("compute update_fence: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_wait_fence(
    enc: *mut ComputeCommandEncoder,
    fence: *mut Fence,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .wait_for_fence(get(fence)?)
            .map_err(|e| format!("compute wait_for_fence: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_compute_encoder_end(enc: *mut ComputeCommandEncoder) -> bool {
    guard(false, || {
        take_box(enc)?.end_encoding();
        Ok(true)
    })
}

/* ---- Render Encoder ---- */

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_new(
    cb: *mut Xm2vCommandBuffer,
    desc: *const Xm2vRenderPassDesc,
) -> *mut RenderCommandEncoder {
    guard(std::ptr::null_mut(), || {
        let cb = get(cb)?;
        let d = get(desc)?;
        let mut rpd = RenderPassDescriptor::default();

        let count = (d.color_attachment_count as usize).min(8);
        for i in 0..count {
            let ca = &d.color_attachments[i];
            if !ca.at.texture.is_null() {
                let att = &mut rpd.color_attachments[i];
                att.texture = Some(get(ca.at.texture)?.texture.clone());
                att.level = ca.at.level as u32;
                att.slice = ca.at.slice as u32;
                att.depth_plane = ca.at.depth_plane as u32;
                if !ca.at.resolve_texture.is_null() {
                    att.resolve_texture = Some(get(ca.at.resolve_texture)?.texture.clone());
                    att.resolve_level = ca.at.resolve_level as u32;
                    att.resolve_slice = ca.at.resolve_slice as u32;
                    att.resolve_depth_plane = ca.at.resolve_depth_plane as u32;
                }
                att.load_action = raw_load(ca.at.load_action)?;
                att.store_action = raw_store(ca.at.store_action)?;
                att.clear_color = ClearColor::new(ca.clear_r, ca.clear_g, ca.clear_b, ca.clear_a);
            }
        }
        if !d.depth.texture.is_null() {
            let att = &mut rpd.depth_attachment;
            att.texture = Some(get(d.depth.texture)?.texture.clone());
            att.level = d.depth.level as u32;
            att.slice = d.depth.slice as u32;
            if !d.depth.resolve_texture.is_null() {
                att.resolve_texture = Some(get(d.depth.resolve_texture)?.texture.clone());
                att.resolve_level = d.depth.resolve_level as u32;
                att.resolve_slice = d.depth.resolve_slice as u32;
                att.resolve_depth_plane = d.depth.resolve_depth_plane as u32;
            }
            att.load_action = raw_load(d.depth.load_action)?;
            att.store_action = raw_store(d.depth.store_action)?;
            att.clear_depth = d.clear_depth;
            att.depth_resolve_filter = raw_depth_resolve(d.depth_resolve_filter)?;
        }
        if !d.stencil.texture.is_null() {
            let att = &mut rpd.stencil_attachment;
            att.texture = Some(get(d.stencil.texture)?.texture.clone());
            att.level = d.stencil.level as u32;
            att.slice = d.stencil.slice as u32;
            if !d.stencil.resolve_texture.is_null() {
                att.resolve_texture = Some(get(d.stencil.resolve_texture)?.texture.clone());
                att.resolve_level = d.stencil.resolve_level as u32;
                att.resolve_slice = d.stencil.resolve_slice as u32;
                att.resolve_depth_plane = d.stencil.resolve_depth_plane as u32;
            }
            att.load_action = raw_load(d.stencil.load_action)?;
            att.store_action = raw_store(d.stencil.store_action)?;
            att.clear_stencil = d.clear_stencil;
            att.stencil_resolve_filter = raw_stencil_resolve(d.stencil_resolve_filter)?;
        }
        if !d.visibility_result_buffer.is_null() {
            rpd.visibility_result_buffer = Some(get(d.visibility_result_buffer)?.buffer.clone());
        }
        rpd.render_target_array_length = d.render_target_array_length as u32;
        rpd.render_target_width = d.render_target_width as u32;
        rpd.render_target_height = d.render_target_height as u32;
        rpd.default_raster_sample_count = d.default_raster_sample_count as u32;
        rpd.tile_width = narrow(d.tile_width, "tileWidth")?;
        rpd.tile_height = narrow(d.tile_height, "tileHeight")?;
        rpd.threadgroup_memory_length =
            narrow(d.threadgroup_memory_length, "threadgroupMemoryLength")?;

        let enc = cb
            .cb
            .render_command_encoder(&rpd)
            .map_err(|e| format!("render_command_encoder: {e:?}"))?;
        Ok(boxed(enc))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_pipeline(
    enc: *mut RenderCommandEncoder,
    pso: *mut Xm2vRenderPipeline,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .set_render_pipeline_state(&get(pso)?.pso)
            .map_err(|e| format!("set_render_pipeline_state: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_depth_stencil(
    enc: *mut RenderCommandEncoder,
    ds: *mut DepthStencilState,
) -> bool {
    guard(false, || {
        let s = if ds.is_null() { None } else { Some(get(ds)?) };
        get_mut(enc)?
            .set_depth_stencil_state(s)
            .map_err(|e| format!("set_depth_stencil_state: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_stencil_reference_values(
    enc: *mut RenderCommandEncoder,
    front: u32,
    back: u32,
) -> bool {
    guard(false, || {
        get_mut(enc)?.set_stencil_front_back_reference_value(front, back);
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_blend_color(
    enc: *mut RenderCommandEncoder,
    r: f32,
    g: f32,
    b: f32,
    a: f32,
) -> bool {
    guard(false, || {
        get_mut(enc)?.set_blend_color(r, g, b, a);
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_viewport(
    enc: *mut RenderCommandEncoder,
    x: f64,
    y: f64,
    w: f64,
    h: f64,
    znear: f64,
    zfar: f64,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .set_viewport(Viewport {
                origin_x: x,
                origin_y: y,
                width: w,
                height: h,
                znear,
                zfar,
            })
            .map_err(|e| format!("set_viewport: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_scissor(
    enc: *mut RenderCommandEncoder,
    x: u64,
    y: u64,
    w: u64,
    h: u64,
) -> bool {
    guard(false, || {
        get_mut(enc)?.set_scissor_rect(ScissorRect {
            x,
            y,
            width: w,
            height: h,
        });
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_viewports(
    enc: *mut RenderCommandEncoder,
    viewports: *const Xm2vViewport,
    count: u64,
) -> bool {
    guard(false, || {
        if viewports.is_null() {
            return Err("set_viewports: no viewports".into());
        }
        let all: Vec<Viewport> = unsafe { std::slice::from_raw_parts(viewports, count as usize) }
            .iter()
            .map(|v| Viewport {
                origin_x: v.x,
                origin_y: v.y,
                width: v.w,
                height: v.h,
                znear: v.znear,
                zfar: v.zfar,
            })
            .collect();
        get_mut(enc)?
            .set_viewports(&all)
            .map_err(|e| format!("set_viewports: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_scissor_rects(
    enc: *mut RenderCommandEncoder,
    rects: *const Xm2vScissorRect,
    count: u64,
) -> bool {
    guard(false, || {
        if rects.is_null() {
            return Err("set_scissor_rects: no rects".into());
        }
        let all: Vec<ScissorRect> = unsafe { std::slice::from_raw_parts(rects, count as usize) }
            .iter()
            .map(|r| ScissorRect {
                x: r.x,
                y: r.y,
                width: r.w,
                height: r.h,
            })
            .collect();
        get_mut(enc)?
            .set_scissor_rects(&all)
            .map_err(|e| format!("set_scissor_rects: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_depth_bias(
    enc: *mut RenderCommandEncoder,
    depth_bias: f32,
    slope_scale: f32,
    clamp: f32,
) -> bool {
    guard(false, || {
        get_mut(enc)?.set_depth_bias(depth_bias, slope_scale, clamp);
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_triangle_fill_mode(
    enc: *mut RenderCommandEncoder,
    mode: u64,
) -> bool {
    guard(false, || {
        let m: TriangleFillMode = raw_enum(mode, "TriangleFillMode")?;
        get_mut(enc)?
            .set_triangle_fill_mode(m)
            .map_err(|e| format!("set_triangle_fill_mode: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_depth_clip_mode(
    enc: *mut RenderCommandEncoder,
    mode: u64,
) -> bool {
    guard(false, || {
        let m: DepthClipMode = raw_enum(mode, "DepthClipMode")?;
        get_mut(enc)?
            .set_depth_clip_mode(m)
            .map_err(|e| format!("set_depth_clip_mode: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_visibility_result_mode(
    enc: *mut RenderCommandEncoder,
    mode: u64,
    offset: u64,
) -> bool {
    guard(false, || {
        let m = match mode {
            0 => VisibilityResultMode::Disabled,
            1 => VisibilityResultMode::Boolean,
            2 => VisibilityResultMode::Counting,
            _ => return Err(format!("invalid VisibilityResultMode: {mode}")),
        };
        get_mut(enc)?
            .set_visibility_result_mode(m, offset)
            .map_err(|e| format!("set_visibility_result_mode: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_color_store_action(
    enc: *mut RenderCommandEncoder,
    action: u64,
    index: u64,
) -> bool {
    guard(false, || {
        let a = raw_store(action)?;
        get_mut(enc)?
            .set_color_store_action(a, index as usize)
            .map_err(|e| format!("set_color_store_action: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_depth_store_action(
    enc: *mut RenderCommandEncoder,
    action: u64,
) -> bool {
    guard(false, || {
        let a = raw_store(action)?;
        get_mut(enc)?
            .set_depth_store_action(a)
            .map_err(|e| format!("set_depth_store_action: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_stencil_store_action(
    enc: *mut RenderCommandEncoder,
    action: u64,
) -> bool {
    guard(false, || {
        let a = raw_store(action)?;
        get_mut(enc)?
            .set_stencil_store_action(a)
            .map_err(|e| format!("set_stencil_store_action: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_cull_mode(
    enc: *mut RenderCommandEncoder,
    mode: u64,
) -> bool {
    guard(false, || {
        let m: CullMode = raw_enum(mode, "CullMode")?;
        get_mut(enc)?.set_cull_mode(m);
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_front_facing_winding(
    enc: *mut RenderCommandEncoder,
    winding: u64,
) -> bool {
    guard(false, || {
        let w: Winding = raw_enum(winding, "Winding")?;
        get_mut(enc)?.set_front_facing_winding(w);
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_vertex_buffer(
    enc: *mut RenderCommandEncoder,
    buf: *mut Xm2vBuffer,
    offset: u64,
    index: u32,
) -> bool {
    guard(false, || {
        let b = if buf.is_null() {
            None
        } else {
            Some(&get(buf)?.buffer)
        };
        get_mut(enc)?
            .set_vertex_buffer(b, offset, index)
            .map_err(|e| format!("set_vertex_buffer: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_vertex_bytes(
    enc: *mut RenderCommandEncoder,
    bytes: *const c_void,
    len: usize,
    index: u32,
) -> bool {
    guard(false, || {
        let slice = if bytes.is_null() || len == 0 {
            &[]
        } else {
            unsafe { std::slice::from_raw_parts(bytes.cast::<u8>(), len) }
        };
        get_mut(enc)?
            .set_vertex_bytes(slice, index)
            .map_err(|e| format!("set_vertex_bytes: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_vertex_texture(
    enc: *mut RenderCommandEncoder,
    tex: *mut Xm2vTexture,
    index: u32,
) -> bool {
    guard(false, || {
        let t = if tex.is_null() {
            None
        } else {
            Some(&get(tex)?.texture)
        };
        get_mut(enc)?
            .set_vertex_texture(t, index)
            .map_err(|e| format!("set_vertex_texture: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_vertex_sampler(
    enc: *mut RenderCommandEncoder,
    samp: *mut Xm2vSampler,
    index: u32,
) -> bool {
    guard(false, || {
        let s = if samp.is_null() {
            None
        } else {
            Some(&get(samp)?.sampler)
        };
        get_mut(enc)?
            .set_vertex_sampler_state(s, index)
            .map_err(|e| format!("set_vertex_sampler_state: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_vertex_sampler_lod(
    enc: *mut RenderCommandEncoder,
    samp: *mut Xm2vSampler,
    lod_min: f32,
    lod_max: f32,
    index: u32,
) -> bool {
    guard(false, || {
        let s = if samp.is_null() {
            None
        } else {
            Some(&get(samp)?.sampler)
        };
        get_mut(enc)?
            .set_vertex_sampler_state_with_lod_clamps(s, lod_min, lod_max, index)
            .map_err(|e| format!("set_vertex_sampler_lod: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_fragment_buffer(
    enc: *mut RenderCommandEncoder,
    buf: *mut Xm2vBuffer,
    offset: u64,
    index: u32,
) -> bool {
    guard(false, || {
        let b = if buf.is_null() {
            None
        } else {
            Some(&get(buf)?.buffer)
        };
        get_mut(enc)?
            .set_fragment_buffer(b, offset, index)
            .map_err(|e| format!("set_fragment_buffer: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_fragment_bytes(
    enc: *mut RenderCommandEncoder,
    bytes: *const c_void,
    len: usize,
    index: u32,
) -> bool {
    guard(false, || {
        let slice = if bytes.is_null() || len == 0 {
            &[]
        } else {
            unsafe { std::slice::from_raw_parts(bytes.cast::<u8>(), len) }
        };
        get_mut(enc)?
            .set_fragment_bytes(slice, index)
            .map_err(|e| format!("set_fragment_bytes: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_fragment_texture(
    enc: *mut RenderCommandEncoder,
    tex: *mut Xm2vTexture,
    index: u32,
) -> bool {
    guard(false, || {
        let t = if tex.is_null() {
            None
        } else {
            Some(&get(tex)?.texture)
        };
        get_mut(enc)?
            .set_fragment_texture(t, index)
            .map_err(|e| format!("set_fragment_texture: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_fragment_sampler(
    enc: *mut RenderCommandEncoder,
    samp: *mut Xm2vSampler,
    index: u32,
) -> bool {
    guard(false, || {
        let s = if samp.is_null() {
            None
        } else {
            Some(&get(samp)?.sampler)
        };
        get_mut(enc)?
            .set_fragment_sampler_state(s, index)
            .map_err(|e| format!("set_fragment_sampler_state: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_fragment_sampler_lod(
    enc: *mut RenderCommandEncoder,
    samp: *mut Xm2vSampler,
    lod_min: f32,
    lod_max: f32,
    index: u32,
) -> bool {
    guard(false, || {
        let s = if samp.is_null() {
            None
        } else {
            Some(&get(samp)?.sampler)
        };
        get_mut(enc)?
            .set_fragment_sampler_state_with_lod_clamps(s, lod_min, lod_max, index)
            .map_err(|e| format!("set_fragment_sampler_lod: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_tile_width(enc: *const RenderCommandEncoder) -> u64 {
    guard(0, || Ok(u64::from(get(enc)?.tile_width())))
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_tile_height(enc: *const RenderCommandEncoder) -> u64 {
    guard(0, || Ok(u64::from(get(enc)?.tile_height())))
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_tile_pipeline(
    enc: *mut RenderCommandEncoder,
    pso: *mut Xm2vTilePipeline,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .set_tile_render_pipeline_state(&get(pso)?.pso)
            .map_err(|e| format!("set_tile_render_pipeline_state: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_tile_buffer(
    enc: *mut RenderCommandEncoder,
    buf: *mut Xm2vBuffer,
    offset: u64,
    index: u32,
) -> bool {
    guard(false, || {
        let b = if buf.is_null() {
            None
        } else {
            Some(&get(buf)?.buffer)
        };
        get_mut(enc)?
            .set_tile_buffer(b, offset, index)
            .map_err(|e| format!("set_tile_buffer: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_tile_bytes(
    enc: *mut RenderCommandEncoder,
    bytes: *const c_void,
    len: usize,
    index: u32,
) -> bool {
    guard(false, || {
        let slice = if bytes.is_null() || len == 0 {
            &[]
        } else {
            unsafe { std::slice::from_raw_parts(bytes.cast::<u8>(), len) }
        };
        get_mut(enc)?
            .set_tile_bytes(slice, index)
            .map_err(|e| format!("set_tile_bytes: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_tile_texture(
    enc: *mut RenderCommandEncoder,
    tex: *mut Xm2vTexture,
    index: u32,
) -> bool {
    guard(false, || {
        let t = if tex.is_null() {
            None
        } else {
            Some(&get(tex)?.texture)
        };
        get_mut(enc)?
            .set_tile_texture(t, index)
            .map_err(|e| format!("set_tile_texture: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_tile_sampler(
    enc: *mut RenderCommandEncoder,
    samp: *mut Xm2vSampler,
    index: u32,
) -> bool {
    guard(false, || {
        let s = if samp.is_null() {
            None
        } else {
            Some(&get(samp)?.sampler)
        };
        get_mut(enc)?
            .set_tile_sampler_state(s, index)
            .map_err(|e| format!("set_tile_sampler_state: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_tile_sampler_lod(
    enc: *mut RenderCommandEncoder,
    samp: *mut Xm2vSampler,
    lod_min: f32,
    lod_max: f32,
    index: u32,
) -> bool {
    guard(false, || {
        let s = if samp.is_null() {
            None
        } else {
            Some(&get(samp)?.sampler)
        };
        get_mut(enc)?
            .set_tile_sampler_state_with_lod_clamps(s, lod_min, lod_max, index)
            .map_err(|e| format!("set_tile_sampler_state_with_lod_clamps: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_set_threadgroup_memory_length(
    enc: *mut RenderCommandEncoder,
    length: u64,
    offset: u64,
    index: u32,
) -> bool {
    guard(false, || {
        let length = narrow(length, "threadgroup memory length")?;
        let offset = narrow(offset, "threadgroup memory offset")?;
        get_mut(enc)?
            .set_threadgroup_memory_length(length, offset, index)
            .map_err(|e| format!("set_threadgroup_memory_length: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_dispatch_threads_per_tile(
    enc: *mut RenderCommandEncoder,
    width: u64,
    height: u64,
    depth: u64,
) -> bool {
    guard(false, || {
        let what = "threads per tile";
        let threads = [narrow(width, what)?, narrow(height, what)?, narrow(depth, what)?];
        get_mut(enc)?
            .dispatch_threads_per_tile(threads)
            .map_err(|e| format!("dispatch_threads_per_tile: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_use_buffer(
    enc: *mut RenderCommandEncoder,
    buf: *mut Xm2vBuffer,
    usage: u64,
    _stages: u64,
) -> bool {
    guard(false, || {
        let u = raw_resource_usage(usage)?;
        get_mut(enc)?
            .use_resource(Resource::Buffer(&get(buf)?.buffer), u)
            .map_err(|e| format!("render use_buffer: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_use_texture(
    enc: *mut RenderCommandEncoder,
    tex: *mut Xm2vTexture,
    usage: u64,
    _stages: u64,
) -> bool {
    guard(false, || {
        let u = raw_resource_usage(usage)?;
        get_mut(enc)?
            .use_resource(Resource::Texture(&get(tex)?.texture), u)
            .map_err(|e| format!("render use_texture: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_draw_primitives(
    enc: *mut RenderCommandEncoder,
    prim: u64,
    vertex_start: u64,
    vertex_count: u64,
    instance_count: u64,
    base_instance: u64,
) -> bool {
    guard(false, || {
        let p: PrimitiveType = raw_enum(prim, "PrimitiveType")?;
        get_mut(enc)?
            .draw_primitives(
                p,
                vertex_start as u32,
                vertex_count as u32,
                instance_count as u32,
                base_instance as u32,
            )
            .map_err(|e| format!("draw_primitives: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_draw_primitives_indirect(
    enc: *mut RenderCommandEncoder,
    prim: u64,
    indirect: *mut Xm2vBuffer,
    indirect_offset: u64,
) -> bool {
    guard(false, || {
        let p: PrimitiveType = raw_enum(prim, "PrimitiveType")?;
        get_mut(enc)?
            .draw_primitives_indirect(p, &get(indirect)?.buffer, indirect_offset)
            .map_err(|e| format!("draw_primitives_indirect: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_draw_indexed_primitives(
    enc: *mut RenderCommandEncoder,
    prim: u64,
    index_count: u64,
    index_type: u64,
    index_buf: *mut Xm2vBuffer,
    index_offset: u64,
    instance_count: u64,
    base_vertex: i64,
    base_instance: u64,
) -> bool {
    guard(false, || {
        let p: PrimitiveType = raw_enum(prim, "PrimitiveType")?;
        let it: IndexType = raw_enum(index_type, "IndexType")?;
        let ib = IndexBuffer {
            buffer: &get(index_buf)?.buffer,
            offset: index_offset,
            index_type: it,
        };
        get_mut(enc)?
            .draw_indexed_primitives(
                p,
                index_count as u32,
                ib,
                instance_count as u32,
                base_vertex as i32,
                base_instance as u32,
            )
            .map_err(|e| format!("draw_indexed_primitives: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_draw_indexed_primitives_indirect(
    enc: *mut RenderCommandEncoder,
    prim: u64,
    index_type: u64,
    index_buf: *mut Xm2vBuffer,
    index_offset: u64,
    indirect: *mut Xm2vBuffer,
    indirect_offset: u64,
) -> bool {
    guard(false, || {
        let p: PrimitiveType = raw_enum(prim, "PrimitiveType")?;
        let it: IndexType = raw_enum(index_type, "IndexType")?;
        let ib = IndexBuffer {
            buffer: &get(index_buf)?.buffer,
            offset: index_offset,
            index_type: it,
        };
        get_mut(enc)?
            .draw_indexed_primitives_indirect(p, ib, &get(indirect)?.buffer, indirect_offset)
            .map_err(|e| format!("draw_indexed_primitives_indirect: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_update_fence(
    enc: *mut RenderCommandEncoder,
    fence: *mut Fence,
    _after_stages: u64,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .update_fence(get(fence)?)
            .map_err(|e| format!("render update_fence: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_wait_fence(
    enc: *mut RenderCommandEncoder,
    fence: *mut Fence,
    _before_stages: u64,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .wait_for_fence(get(fence)?)
            .map_err(|e| format!("render wait_for_fence: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_render_encoder_end(enc: *mut RenderCommandEncoder) -> bool {
    guard(false, || {
        take_box(enc)?.end_encoding();
        Ok(true)
    })
}

/* ---- Blit Encoder ---- */

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_new(cb: *mut Xm2vCommandBuffer) -> *mut BlitCommandEncoder {
    guard(std::ptr::null_mut(), || {
        let enc = get(cb)?
            .cb
            .blit_command_encoder()
            .map_err(|e| format!("blit_command_encoder: {e:?}"))?;
        Ok(boxed(enc))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_copy_buffer_to_buffer(
    enc: *mut BlitCommandEncoder,
    src: *mut Xm2vBuffer,
    src_off: u64,
    dst: *mut Xm2vBuffer,
    dst_off: u64,
    size: u64,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .copy_from_buffer_to_buffer(
                &get(src)?.buffer,
                src_off,
                &get(dst)?.buffer,
                dst_off,
                size,
            )
            .map_err(|e| format!("copy_from_buffer_to_buffer: {e:?}"))?;
        Ok(true)
    })
}

fn blit_option(options: u64) -> Result<BlitOption, String> {
    match options {
        0 => Ok(BlitOption::None),
        1 => Ok(BlitOption::DepthFromDepthStencil),
        2 => Ok(BlitOption::StencilFromDepthStencil),
        other => Err(format!("blit options {other:#x}: unsupported MTLBlitOption")),
    }
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_copy_buffer_to_texture(
    enc: *mut BlitCommandEncoder,
    src: *mut Xm2vBuffer,
    src_off: u64,
    src_bpr: u64,
    src_bpi: u64,
    w: u64,
    h: u64,
    d: u64,
    dst: *mut Xm2vTexture,
    dst_slice: u64,
    dst_level: u64,
    dx: u64,
    dy: u64,
    dz: u64,
    options: u64,
) -> bool {
    guard(false, || {
        let option = blit_option(options)?;
        get_mut(enc)?
            .copy_from_buffer_with_options(
                &get(src)?.buffer,
                BufferLayout {
                    offset: src_off,
                    bytes_per_row: src_bpr,
                    bytes_per_image: src_bpi,
                },
                [w as u32, h as u32, d as u32],
                &get(dst)?.texture,
                TexturePlace {
                    slice: dst_slice as u32,
                    level: dst_level as u32,
                    origin: [dx as u32, dy as u32, dz as u32],
                },
                option,
            )
            .map_err(|e| format!("copy_from_buffer_to_texture: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_copy_texture_to_buffer(
    enc: *mut BlitCommandEncoder,
    src: *mut Xm2vTexture,
    src_slice: u64,
    src_level: u64,
    sx: u64,
    sy: u64,
    sz: u64,
    w: u64,
    h: u64,
    d: u64,
    dst: *mut Xm2vBuffer,
    dst_off: u64,
    dst_bpr: u64,
    dst_bpi: u64,
    options: u64,
) -> bool {
    guard(false, || {
        let option = blit_option(options)?;
        get_mut(enc)?
            .copy_from_texture_to_buffer_with_options(
                &get(src)?.texture,
                TexturePlace {
                    slice: src_slice as u32,
                    level: src_level as u32,
                    origin: [sx as u32, sy as u32, sz as u32],
                },
                [w as u32, h as u32, d as u32],
                &get(dst)?.buffer,
                BufferLayout {
                    offset: dst_off,
                    bytes_per_row: dst_bpr,
                    bytes_per_image: dst_bpi,
                },
                option,
            )
            .map_err(|e| format!("copy_from_texture_to_buffer: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_copy_texture_to_texture(
    enc: *mut BlitCommandEncoder,
    src: *mut Xm2vTexture,
    src_slice: u64,
    src_level: u64,
    sx: u64,
    sy: u64,
    sz: u64,
    w: u64,
    h: u64,
    d: u64,
    dst: *mut Xm2vTexture,
    dst_slice: u64,
    dst_level: u64,
    dx: u64,
    dy: u64,
    dz: u64,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .copy_from_texture(
                &get(src)?.texture,
                TexturePlace {
                    slice: src_slice as u32,
                    level: src_level as u32,
                    origin: [sx as u32, sy as u32, sz as u32],
                },
                [w as u32, h as u32, d as u32],
                &get(dst)?.texture,
                TexturePlace {
                    slice: dst_slice as u32,
                    level: dst_level as u32,
                    origin: [dx as u32, dy as u32, dz as u32],
                },
            )
            .map_err(|e| format!("copy_from_texture_to_texture: {e:?}"))?;
        Ok(true)
    })
}

fn texture_slice_count(td: &TextureDescriptor) -> u32 {
    match td.texture_type {
        TextureType::Cube => 6,
        TextureType::CubeArray => td.array_length.saturating_mul(6),
        _ => td.array_length.max(1),
    }
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_copy_texture(
    enc: *mut BlitCommandEncoder,
    src: *mut Xm2vTexture,
    dst: *mut Xm2vTexture,
) -> bool {
    guard(false, || {
        let enc = get_mut(enc)?;
        let src = get(src)?;
        let dst = get(dst)?;
        let sd = src.texture.descriptor();
        let dd = dst.texture.descriptor();
        let slices = texture_slice_count(sd).min(texture_slice_count(dd));
        let levels = sd.mipmap_level_count.min(dd.mipmap_level_count);
        for level in 0..levels {
            let w = (sd.width >> level).max(1).min((dd.width >> level).max(1));
            let h = (sd.height >> level).max(1).min((dd.height >> level).max(1));
            let d = (sd.depth >> level).max(1).min((dd.depth >> level).max(1));
            for slice in 0..slices {
                enc.copy_from_texture(
                    &src.texture,
                    TexturePlace {
                        slice,
                        level,
                        origin: [0, 0, 0],
                    },
                    [w, h, d],
                    &dst.texture,
                    TexturePlace {
                        slice,
                        level,
                        origin: [0, 0, 0],
                    },
                )
                .map_err(|e| format!("copy_texture(level={level}, slice={slice}): {e:?}"))?;
            }
        }
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_copy_texture_slices(
    enc: *mut BlitCommandEncoder,
    src: *mut Xm2vTexture,
    src_slice: u64,
    src_level: u64,
    dst: *mut Xm2vTexture,
    dst_slice: u64,
    dst_level: u64,
    slice_count: u64,
    level_count: u64,
) -> bool {
    guard(false, || {
        let enc = get_mut(enc)?;
        let src = get(src)?;
        let dst = get(dst)?;
        let sd = src.texture.descriptor();
        for l in 0..(level_count as u32) {
            let sl = (src_level as u32) + l;
            let dl = (dst_level as u32) + l;
            let w = (sd.width >> sl).max(1);
            let h = (sd.height >> sl).max(1);
            let d = (sd.depth >> sl).max(1);
            for s in 0..(slice_count as u32) {
                enc.copy_from_texture(
                    &src.texture,
                    TexturePlace {
                        slice: (src_slice as u32) + s,
                        level: sl,
                        origin: [0, 0, 0],
                    },
                    [w, h, d],
                    &dst.texture,
                    TexturePlace {
                        slice: (dst_slice as u32) + s,
                        level: dl,
                        origin: [0, 0, 0],
                    },
                )
                .map_err(|e| format!("copy_texture_slices(l={l}, s={s}): {e:?}"))?;
            }
        }
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_optimize_contents(
    _enc: *mut BlitCommandEncoder,
    _tex: *mut Xm2vTexture,
    _for_gpu: bool,
) -> bool {
    true
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_optimize_contents_slice_level(
    _enc: *mut BlitCommandEncoder,
    _tex: *mut Xm2vTexture,
    _slice: u64,
    _level: u64,
    _for_gpu: bool,
) -> bool {
    true
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_synchronize_texture_slice_level(
    enc: *mut BlitCommandEncoder,
    tex: *mut Xm2vTexture,
    _slice: u64,
    _level: u64,
) -> bool {
    xm2v_blit_encoder_synchronize_texture(enc, tex)
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_fill_buffer(
    enc: *mut BlitCommandEncoder,
    buf: *mut Xm2vBuffer,
    location: u64,
    length: u64,
    value: u8,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .fill_buffer(
                &get(buf)?.buffer,
                location..location.saturating_add(length),
                value,
            )
            .map_err(|e| format!("fill_buffer: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_generate_mipmaps(
    enc: *mut BlitCommandEncoder,
    tex: *mut Xm2vTexture,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .generate_mipmaps(&get(tex)?.texture)
            .map_err(|e| format!("generate_mipmaps: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_synchronize_buffer(
    enc: *mut BlitCommandEncoder,
    buf: *mut Xm2vBuffer,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .synchronize_resource(Resource::Buffer(&get(buf)?.buffer))
            .map_err(|e| format!("synchronize_buffer: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_synchronize_texture(
    enc: *mut BlitCommandEncoder,
    tex: *mut Xm2vTexture,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .synchronize_resource(Resource::Texture(&get(tex)?.texture))
            .map_err(|e| format!("synchronize_texture: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_update_fence(
    enc: *mut BlitCommandEncoder,
    fence: *mut Fence,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .update_fence(get(fence)?)
            .map_err(|e| format!("blit update_fence: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_wait_fence(
    enc: *mut BlitCommandEncoder,
    fence: *mut Fence,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .wait_for_fence(get(fence)?)
            .map_err(|e| format!("blit wait_for_fence: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_blit_encoder_end(enc: *mut BlitCommandEncoder) -> bool {
    guard(false, || {
        take_box(enc)?.end_encoding();
        Ok(true)
    })
}

/* ---- Resource State Encoder ---- */

/// `MTLRegion`, in tiles
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Xm2vRegion {
    pub origin: [u64; 3],
    pub size: [u64; 3],
}

#[no_mangle]
pub extern "C" fn xm2v_resource_state_encoder_new(
    cb: *mut Xm2vCommandBuffer,
) -> *mut ResourceStateCommandEncoder {
    guard(std::ptr::null_mut(), || {
        let enc = get(cb)?
            .cb
            .resource_state_command_encoder()
            .map_err(|e| format!("resource_state_command_encoder: {e:?}"))?;
        Ok(boxed(enc))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_resource_state_encoder_update_mappings(
    enc: *mut ResourceStateCommandEncoder,
    tex: *mut Xm2vTexture,
    mode: u64,
    regions: *const Xm2vRegion,
    levels: *const u64,
    slices: *const u64,
    count: u64,
) -> bool {
    guard(false, || {
        let mode = match mode {
            0 => SparseTextureMappingMode::Map,
            1 => SparseTextureMappingMode::Unmap,
            _ => return Err(format!("no MTLSparseTextureMappingMode is {mode}")),
        };
        if count == 0 {
            return Ok(true);
        }
        if regions.is_null() || levels.is_null() || slices.is_null() {
            return Err("update_texture_mappings: null array".to_string());
        }
        let n = usize::try_from(count).map_err(|_| "update_texture_mappings: count")?;
        let (regions, levels, slices) = unsafe {
            (
                std::slice::from_raw_parts(regions, n),
                std::slice::from_raw_parts(levels, n),
                std::slice::from_raw_parts(slices, n),
            )
        };
        let mappings: Vec<_> = regions
            .iter()
            .zip(levels.iter().zip(slices))
            .map(|(region, (&level, &slice))| SparseTextureMapping {
                region: Region {
                    origin: region.origin.map(saturated),
                    size: region.size.map(saturated),
                },
                level: saturated(level),
                slice: saturated(slice),
            })
            .collect();
        get_mut(enc)?
            .update_texture_mappings(&get(tex)?.texture, mode, &mappings)
            .map_err(|e| format!("update_texture_mappings: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_resource_state_encoder_update_fence(
    enc: *mut ResourceStateCommandEncoder,
    fence: *mut Fence,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .update_fence(get(fence)?)
            .map_err(|e| format!("resource state update_fence: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_resource_state_encoder_wait_fence(
    enc: *mut ResourceStateCommandEncoder,
    fence: *mut Fence,
) -> bool {
    guard(false, || {
        get_mut(enc)?
            .wait_for_fence(get(fence)?)
            .map_err(|e| format!("resource state wait_for_fence: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_resource_state_encoder_end(enc: *mut ResourceStateCommandEncoder) -> bool {
    guard(false, || {
        take_box(enc)?.end_encoding();
        Ok(true)
    })
}

/* ---- Events & Fences ---- */

#[no_mangle]
pub extern "C" fn xm2v_event_new(dev: *mut Xm2vDevice) -> *mut Event {
    guard(std::ptr::null_mut(), || {
        let ev = get(dev)?
            .inner
            .device
            .new_event()
            .map_err(|e| format!("new_event: {e:?}"))?;
        Ok(boxed(ev))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_event_release(ev: *mut Event) {
    release(ev);
}

#[no_mangle]
pub extern "C" fn xm2v_shared_event_new(dev: *mut Xm2vDevice) -> *mut SharedEvent {
    guard(std::ptr::null_mut(), || {
        let ev = get(dev)?
            .inner
            .device
            .new_shared_event()
            .map_err(|e| format!("new_shared_event: {e:?}"))?;
        Ok(boxed(ev))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_shared_event_new_with_handle(
    _dev: *mut Xm2vDevice,
    handle: *const Xm2vSharedEventHandle,
) -> *mut SharedEvent {
    guard(std::ptr::null_mut(), || Ok(boxed(get(handle)?.event.clone())))
}

#[no_mangle]
pub extern "C" fn xm2v_shared_event_release(ev: *mut SharedEvent) {
    release(ev);
}

#[no_mangle]
pub extern "C" fn xm2v_shared_event_signaled_value(ev: *const SharedEvent) -> u64 {
    guard(0, || Ok(get(ev)?.signaled_value()))
}

#[no_mangle]
pub extern "C" fn xm2v_shared_event_set_signaled_value(ev: *const SharedEvent, value: u64) {
    let _ = guard((), || {
        get(ev)?.set_signaled_value(value);
        Ok(())
    });
}

#[no_mangle]
pub extern "C" fn xm2v_shared_event_wait_until(
    ev: *const SharedEvent,
    value: u64,
    timeout_ms: u64,
) -> bool {
    guard(false, || {
        let dur = if timeout_ms == u64::MAX {
            Duration::MAX
        } else {
            Duration::from_millis(timeout_ms)
        };
        get(ev)?
            .wait_until_signaled_value(value, dur)
            .map_err(|e| format!("wait_until_signaled_value: {e:?}"))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_shared_event_notify(
    ev: *const SharedEvent,
    value: u64,
    cb: Option<Xm2vSharedEventNotifyFn>,
    ctx: *mut c_void,
) -> bool {
    guard(false, || {
        let ev = get(ev)?;
        let cb = cb.ok_or_else(|| "null notify callback".to_string())?;
        let ctx_addr = ctx as usize;
        ev.notify_listener(value, move |signaled| {
            cb(ctx_addr as *mut c_void, signaled);
        })
        .map_err(|e| format!("notify_listener: {e:?}"))?;
        Ok(true)
    })
}

#[no_mangle]
pub extern "C" fn xm2v_shared_event_new_handle(
    ev: *const SharedEvent,
) -> *mut Xm2vSharedEventHandle {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(Xm2vSharedEventHandle {
            event: get(ev)?.clone(),
        }))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_shared_event_handle_release(h: *mut Xm2vSharedEventHandle) {
    release(h);
}

#[no_mangle]
pub extern "C" fn xm2v_fence_new(dev: *mut Xm2vDevice) -> *mut Fence {
    guard(std::ptr::null_mut(), || {
        Ok(boxed(get(dev)?.inner.device.new_fence()))
    })
}

#[no_mangle]
pub extern "C" fn xm2v_fence_release(f: *mut Fence) {
    release(f);
}
