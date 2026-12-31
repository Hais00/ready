// SPDX-License-Identifier: GPL-3.0-only
//! A snapshot belongs to one function in one guest library. Keep an ID, never a
//! second copy of the library or an unaccounted reference to its module bytes.
use super::*;
use crate::{resources::symbol, wire::u32le};
use metal2vulkan::{
    library::{FunctionConstantValue, FunctionConstantValues},
    metal::DataType,
};

const WIDTH: usize = 16;
const LIMIT: usize = 64;
pub const MAX_BYTES: usize = 4096 + WIDTH * LIMIT;

pub struct Specialization {
    library: u64,
    name: String,
    values: FunctionConstantValues,
}

impl Specialization {
    pub fn parse(library: u64, length: u64, count: u64, payload: &[u8]) -> Result<Self> {
        if library == 0
            || count > LIMIT as u64
            || !(1..=4096).contains(&length)
            || payload.len() != length as usize + WIDTH * count as usize
        {
            return Err("invalid Metal specialization length".into());
        }
        let (name, records) = payload.split_at(length as usize);
        let name = symbol(name)?.to_owned();
        let mut values = FunctionConstantValues::defaults();
        let mut last = None;
        for record in records.as_chunks::<WIDTH>().0 {
            let index = u32le(record);
            let kind = u32le(&record[4..]);
            let bits = u32le(&record[8..]);
            if index > u16::MAX as u32
                || last.is_some_and(|prev| prev >= index)
                || u32le(&record[12..]) != 0
            {
                return Err("invalid or duplicate Metal function constant".into());
            }
            // The wire representation is little-endian and zero-padded. Signed
            // values and floating point payloads retain their original bit pattern.
            let width = match kind {
                3 | 29 | 33 => 4, // float, int, uint
                16 | 37 | 41 if bits <= u16::MAX as u32 => 2,
                45 | 49 if bits <= u8::MAX as u32 => 1,
                53 if bits <= 1 => 1,
                _ => return Err("unsupported Metal constant type or value".into()),
            };
            let value =
                FunctionConstantValue::new(DataType::try_from(kind)?, &record[8..8 + width]);
            values = values.with_index(index, value);
            last = Some(index);
        }
        Ok(Self {
            library,
            name,
            values,
        })
    }

    pub fn validate(&self, libraries: &std::collections::HashMap<u64, rt::Library>) -> Result<()> {
        self.function(libraries, &self.name)?;
        Ok(())
    }

    pub fn function(
        &self,
        libraries: &std::collections::HashMap<u64, rt::Library>,
        name: &str,
    ) -> Result<rt::FunctionDescriptor> {
        if self.name != name {
            return Err("specialized Metal function name mismatch".into());
        }
        let lib = libraries
            .get(&self.library)
            .ok_or("unknown Metal library")?;
        let mut desc = rt::FunctionDescriptor::new(lib.function(name)?).with_specialized(true);
        desc.constants = self.values.clone();
        Ok(desc)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn packet(entries: &[[u32; 4]]) -> Vec<u8> {
        let mut data = b"k".to_vec();
        data.extend(entries.iter().flatten().flat_map(|x| x.to_le_bytes()));
        data
    }
    #[test]
    fn typed_values_and_limits() {
        let entries = [
            [0, 3, 0x80000000, 0],
            [1, 16, 0x7e02, 0],
            [2, 29, u32::MAX, 0],
            [3, 33, 12, 0],
            [4, 37, 0xffff, 0],
            [5, 41, 9, 0],
            [6, 45, 0xff, 0],
            [7, 49, 10, 0],
            [65535, 53, 1, 0],
        ];
        let s = Specialization::parse(1, 1, 9, &packet(&entries)).unwrap();
        let values = &s.values.by_index;
        assert_eq!(values.len(), 9);
        assert_eq!(values[&0].bytes.as_ref(), [0, 0, 0, 128]);
        assert_eq!(values[&1].bytes.as_ref(), [2, 126]);
        assert_eq!(values[&2].bytes.as_ref(), [255; 4]);
        assert_eq!(values[&6].bytes.as_ref(), [255]);
        assert_eq!(values[&65535].bytes.as_ref(), [1]);
        for bad in [
            [0, 53, 2, 0],
            [0, 29, 1, 1],
            [0, 16, 65536, 0],
            [0, 45, 256, 0],
            [0, 4, 0, 0],
            [65536, 3, 0, 0],
        ] {
            assert!(Specialization::parse(1, 1, 1, &packet(&[bad])).is_err());
        }
        for pair in [[entries[0], entries[0]], [entries[1], entries[0]]] {
            assert!(Specialization::parse(1, 1, 2, &packet(&pair)).is_err());
        }
        assert!(Specialization::parse(1, 1, 0, b"k").is_ok());
        assert!(Specialization::parse(1, 1, 1, b"k").is_err());
        assert!(Specialization::parse(1, u64::MAX, 0, b"k").is_err());
        assert!(Specialization::parse(1, 1, 65, &packet(&[entries[0]; 65])).is_err());
    }
    #[test]
    fn binds_variants_to_one_known_kernel() {
        let shader = br#"#include <metal_stdlib>
using namespace metal;
constant int scene [[function_constant(0)]];
kernel void k(device int *result [[buffer(0)]]) { result[0]=scene; }
kernel void displayIntegrated(device int *result [[buffer(0)]]) { result[0]=2; }
"#;
        let bytes = compiler::compile(shader, 0x00030000, 1).unwrap();
        let mut libraries =
            std::collections::HashMap::from([(5, rt::Library::from_metallib(&bytes).unwrap())]);
        let make = |scene| Specialization::parse(5, 1, 1, &packet(&[[0, 29, scene, 0]])).unwrap();
        let glass = make(0);
        let forest = make(1);
        let a = glass.function(&libraries, "k").unwrap();
        let b = forest.function(&libraries, "k").unwrap();
        assert!(a.specialized && b.specialized);
        assert_ne!(a, b);
        assert_eq!(a.constants.by_index[&0].bytes.as_ref(), 0i32.to_le_bytes());
        assert_eq!(b.constants.by_index[&0].bytes.as_ref(), 1i32.to_le_bytes());
        assert!(glass.function(&libraries, "displayIntegrated").is_err());
        assert!(Specialization::parse(5, 7, 0, b"missing")
            .unwrap()
            .validate(&libraries)
            .is_err());
        libraries.remove(&5);
        assert!(forest.validate(&libraries).is_err());
    }
}
