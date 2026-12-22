// SPDX-License-Identifier: GPL-2.0-or-later
//! `MTLArgumentEncoder` implementation over `metal2vulkan::bind::ArgumentBufferLayout`.

use crate::state::{Xm2vBuffer, Xm2vComputePipeline, Xm2vRenderPipeline, Xm2vSampler, Xm2vTexture};
use metal2vulkan::bind::{ArgumentBufferLayout, ArgumentMember, ArgumentType};
use metal2vulkan_runtime::Buffer;
use std::ptr::NonNull;
use std::sync::Arc;

struct TargetBuffer {
    buffer: Buffer,
    contents: NonNull<u8>,
    length: u64,
    offset: u64,
    managed: bool,
}

// SAFETY: `contents` points into `buffer`'s host mapping which lives as long as `buffer`.
unsafe impl Send for TargetBuffer {}
unsafe impl Sync for TargetBuffer {}

/// C handle `Xm2vArgumentEncoder`.
pub struct Xm2vArgumentEncoder {
    layout: Arc<ArgumentBufferLayout>,
    target: Option<TargetBuffer>,
}

impl Xm2vArgumentEncoder {
    pub fn new(layout: Arc<ArgumentBufferLayout>) -> Self {
        Self {
            layout,
            target: None,
        }
    }

    pub fn encoded_length(&self) -> u64 {
        self.layout.encoded_length
    }

    pub fn alignment(&self) -> u64 {
        self.layout.alignment.max(1)
    }

    pub fn set_argument_buffer(
        &mut self,
        buf: Option<&Xm2vBuffer>,
        offset: u64,
    ) -> Result<(), String> {
        let Some(b) = buf else {
            self.target = None;
            return Ok(());
        };
        let contents = b
            .buffer
            .contents()
            .or(b.host_ptr)
            .ok_or_else(|| "argument buffer has no host mapping".to_string())?;
        let length = b.buffer.length();
        if offset > length {
            return Err(format!(
                "argument buffer offset {offset} past buffer length {length}"
            ));
        }
        self.target = Some(TargetBuffer {
            buffer: b.buffer.clone(),
            contents,
            length,
            offset,
            managed: b.managed,
        });
        Ok(())
    }

    pub fn set_argument_buffer_array_element(
        &mut self,
        buf: Option<&Xm2vBuffer>,
        start_offset: u64,
        array_element: u64,
    ) -> Result<(), String> {
        let stride = self.layout.encoded_length;
        let offset = start_offset
            .checked_add(
                array_element
                    .checked_mul(stride)
                    .ok_or_else(|| "argument buffer array offset overflow".to_string())?,
            )
            .ok_or_else(|| "argument buffer offset overflow".to_string())?;
        self.set_argument_buffer(buf, offset)
    }

    fn write_u64(&self, index: u32, expected: ArgumentType, value: u64) -> Result<(), String> {
        let target = self
            .target
            .as_ref()
            .ok_or_else(|| "no argument buffer set".to_string())?;
        let Some((member_off, member)) = find_argument(&self.layout, index) else {
            // Metal silently ignores indices outside the argument buffer layout.
            return Ok(());
        };
        if member.ty != expected {
            return Err(format!(
                "argument index {index} has type {:?}, expected {expected:?}",
                member.ty
            ));
        }
        let byte_off = target
            .offset
            .checked_add(member_off)
            .ok_or_else(|| "argument offset overflow".to_string())?;
        if byte_off.saturating_add(8) > target.length {
            return Err(format!(
                "argument index {index} write at {byte_off}+8 exceeds buffer length {}",
                target.length
            ));
        }
        unsafe {
            let dst = target.contents.as_ptr().add(byte_off as usize);
            std::ptr::copy_nonoverlapping(value.to_le_bytes().as_ptr(), dst, 8);
        }
        if target.managed {
            let _ = target.buffer.did_modify_range(byte_off, 8);
        }
        Ok(())
    }

    pub fn set_buffer(
        &self,
        buf: Option<&Xm2vBuffer>,
        offset: u64,
        index: u32,
    ) -> Result<(), String> {
        let addr = match buf {
            Some(b) => b.buffer.gpu_address().wrapping_add(offset),
            None => 0,
        };
        self.write_u64(index, ArgumentType::Buffer, addr)
    }

    pub fn set_texture(&self, tex: Option<&Xm2vTexture>, index: u32) -> Result<(), String> {
        let id = match tex {
            Some(t) => t.texture.gpu_resource_id().to_bits(),
            None => 0,
        };
        self.write_u64(index, ArgumentType::Texture, id)
    }

    pub fn set_sampler(&self, samp: Option<&Xm2vSampler>, index: u32) -> Result<(), String> {
        let id = match samp {
            Some(s) => s.sampler.gpu_resource_id().to_bits(),
            None => 0,
        };
        self.write_u64(index, ArgumentType::Sampler, id)
    }

    pub fn set_compute_pipeline(
        &self,
        pso: Option<&Xm2vComputePipeline>,
        index: u32,
    ) -> Result<(), String> {
        if pso.is_some() {
            return Err("compute pipeline gpuResourceID not supported".to_string());
        }
        self.write_u64(index, ArgumentType::ComputePipelineState, 0)
    }

    pub fn set_render_pipeline(
        &self,
        pso: Option<&Xm2vRenderPipeline>,
        index: u32,
    ) -> Result<(), String> {
        if pso.is_some() {
            return Err("render pipeline gpuResourceID not supported".to_string());
        }
        self.write_u64(index, ArgumentType::RenderPipelineState, 0)
    }

    pub fn constant_data(&self, index: u32) -> Result<NonNull<u8>, String> {
        let target = self
            .target
            .as_ref()
            .ok_or_else(|| "no argument buffer set".to_string())?;
        let (member_off, member) = find_argument(&self.layout, index)
            .ok_or_else(|| format!("argument index {index} not found"))?;
        if member.ty != ArgumentType::Constant {
            return Err(format!(
                "argument index {index} is {:?}, not Constant",
                member.ty
            ));
        }
        let byte_off = target
            .offset
            .checked_add(member_off)
            .ok_or_else(|| "constant offset overflow".to_string())?;
        if byte_off.saturating_add(member.size) > target.length {
            return Err(format!(
                "constant index {index} at {byte_off}+{} exceeds buffer length {}",
                member.size, target.length
            ));
        }
        let ptr = unsafe { target.contents.as_ptr().add(byte_off as usize) };
        NonNull::new(ptr).ok_or_else(|| "null constant pointer".to_string())
    }

    pub fn new_nested(&self, index: u32) -> Result<Xm2vArgumentEncoder, String> {
        let (_, member) = find_argument(&self.layout, index)
            .ok_or_else(|| format!("nested argument index {index} not found"))?;
        let nested = member
            .layout
            .as_ref()
            .ok_or_else(|| format!("argument index {index} has no nested argument buffer layout"))?;
        Ok(Xm2vArgumentEncoder::new(Arc::clone(nested)))
    }
}

fn find_argument(layout: &ArgumentBufferLayout, target_id: u32) -> Option<(u64, &ArgumentMember)> {
    for m in &layout.members {
        let ids_per = u64::from(m.ids_per_element.max(1));
        let span = u64::from(m.count) * ids_per;
        let start = u64::from(m.id);
        let end = start + span;
        let t = u64::from(target_id);
        if t < start || t >= end {
            continue;
        }
        let rel = t - start;
        let elem = rel / ids_per;
        let sub_id = (rel % ids_per) as u32;
        let elem_off = m.offset + elem * m.stride;
        if m.ty == ArgumentType::Struct {
            if let Some(ref sub) = m.layout {
                if let Some((sub_off, sub_m)) = find_argument(sub, sub_id) {
                    return Some((elem_off + sub_off, sub_m));
                }
            }
        } else {
            return Some((elem_off, m));
        }
    }
    None
}
