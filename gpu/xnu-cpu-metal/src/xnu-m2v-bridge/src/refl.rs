// SPDX-License-Identifier: GPL-2.0-or-later
//! Pipeline reflection JSON serialization matching `XnuCpuMetalPlugin.mm`'s parser.

use metal2vulkan::reflection::{
    ArrayType, Binding, PointerType, StructType, TextureReferenceType,
};

fn json_str(j: &mut String, s: &str) {
    j.push('"');
    for c in s.chars() {
        match c {
            '"' => j.push_str("\\\""),
            '\\' => j.push_str("\\\\"),
            c if (c as u32) < 0x20 => j.push_str(&format!("\\u{:04x}", c as u32)),
            c => j.push(c),
        }
    }
    j.push('"');
}

fn json_key(j: &mut String, k: &str) {
    if !j.ends_with('{') {
        j.push(',');
    }
    json_str(j, k);
    j.push(':');
}

fn json_num(j: &mut String, k: &str, v: u64) {
    json_key(j, k);
    j.push_str(&v.to_string());
}

fn json_bool(j: &mut String, k: &str, v: bool) {
    json_key(j, k);
    j.push_str(if v { "true" } else { "false" });
}

pub fn json_bindings(j: &mut String, bindings: &[Binding]) {
    j.push('[');
    for (n, b) in bindings.iter().enumerate() {
        if n > 0 {
            j.push(',');
        }
        j.push('{');
        json_key(j, "name");
        json_str(j, b.name());
        json_num(j, "type", u64::from(b.binding_type().as_raw()));
        json_num(j, "access", u64::from(b.access().as_raw()));
        json_num(j, "index", u64::from(b.index()));
        json_bool(j, "used", b.is_used());
        json_bool(j, "argument", b.is_argument());
        if let Some(buf) = b.buffer() {
            json_key(j, "buffer");
            j.push('{');
            json_num(j, "alignment", buf.buffer_alignment());
            json_num(j, "dataSize", buf.buffer_data_size());
            json_num(j, "dataType", u64::from(buf.buffer_data_type().as_raw()));
            if let Some(st) = buf.buffer_struct_type() {
                json_key(j, "struct");
                json_struct(j, &st);
            }
            if let Some(pt) = buf.buffer_pointer_type() {
                json_key(j, "pointer");
                json_pointer(j, &pt);
            }
            j.push('}');
        }
        if let Some(t) = b.texture() {
            json_key(j, "texture");
            j.push('{');
            json_num(j, "textureType", u64::from(t.texture_type().as_raw()));
            json_num(j, "dataType", u64::from(t.texture_data_type().as_raw()));
            json_bool(j, "depth", t.is_depth_texture());
            json_num(j, "arrayLength", u64::from(t.array_length()));
            j.push('}');
        }
        if let Some(t) = b.threadgroup() {
            json_key(j, "threadgroup");
            j.push('{');
            json_num(j, "alignment", t.threadgroup_memory_alignment());
            json_num(j, "dataSize", t.threadgroup_memory_data_size());
            j.push('}');
        }
        if let Some(p) = b.object_payload() {
            json_key(j, "payload");
            j.push('{');
            json_num(j, "alignment", p.object_payload_alignment());
            json_num(j, "dataSize", p.object_payload_data_size());
            j.push('}');
        }
        j.push('}');
    }
    j.push(']');
}

fn json_struct(j: &mut String, st: &StructType) {
    j.push_str("{\"members\":[");
    for (n, m) in st.members().enumerate() {
        if n > 0 {
            j.push(',');
        }
        j.push('{');
        json_key(j, "name");
        json_str(j, m.name());
        json_num(j, "offset", m.offset());
        json_num(j, "dataType", u64::from(m.data_type().as_raw()));
        json_num(j, "argumentIndex", u64::from(m.argument_index()));
        if let Some(s) = m.struct_type() {
            json_key(j, "struct");
            json_struct(j, &s);
        }
        if let Some(a) = m.array_type() {
            json_key(j, "array");
            json_array(j, &a);
        }
        if let Some(t) = m.texture_reference_type() {
            json_key(j, "textureReference");
            json_texture_reference(j, t);
        }
        if let Some(p) = m.pointer_type() {
            json_key(j, "pointer");
            json_pointer(j, &p);
        }
        j.push('}');
    }
    j.push_str("]}");
}

fn json_array(j: &mut String, a: &ArrayType) {
    j.push('{');
    json_num(j, "elementType", u64::from(a.element_type().as_raw()));
    json_num(j, "arrayLength", u64::from(a.array_length()));
    json_num(j, "stride", a.stride());
    json_num(j, "argumentIndexStride", u64::from(a.argument_index_stride()));
    if let Some(s) = a.element_struct_type() {
        json_key(j, "struct");
        json_struct(j, &s);
    }
    if let Some(e) = a.element_array_type() {
        json_key(j, "array");
        json_array(j, &e);
    }
    if let Some(t) = a.element_texture_reference_type() {
        json_key(j, "textureReference");
        json_texture_reference(j, t);
    }
    if let Some(p) = a.element_pointer_type() {
        json_key(j, "pointer");
        json_pointer(j, &p);
    }
    j.push('}');
}

fn json_pointer(j: &mut String, p: &PointerType) {
    j.push('{');
    json_num(j, "elementType", u64::from(p.element_type().as_raw()));
    json_num(j, "access", u64::from(p.access().as_raw()));
    json_num(j, "alignment", p.alignment());
    json_num(j, "dataSize", p.data_size());
    json_bool(j, "elementIsArgumentBuffer", p.element_is_argument_buffer());
    if let Some(s) = p.element_struct_type() {
        json_key(j, "struct");
        json_struct(j, &s);
    }
    if let Some(a) = p.element_array_type() {
        json_key(j, "array");
        json_array(j, &a);
    }
    j.push('}');
}

fn json_texture_reference(j: &mut String, t: &TextureReferenceType) {
    j.push('{');
    json_num(j, "dataType", u64::from(t.texture_data_type().as_raw()));
    json_num(j, "textureType", u64::from(t.texture_type().as_raw()));
    json_num(j, "access", u64::from(t.access().as_raw()));
    json_bool(j, "depth", t.is_depth_texture());
    j.push('}');
}
