//! Just enough of the WebAssembly binary format to check an .rfm1 before running it: its custom
//! sections (the manifest), imports, exports and memory. (The WebAssembly core specification,
//! "Binary format": sections, LEB128 integers, names.)

pub const MAGIC: [u8; 8] = [0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00];

/// Whether these bytes start like a WebAssembly module (version 1).
pub fn is_wasm(bytes: &[u8]) -> bool {
    bytes.len() >= 8 && bytes[..8] == MAGIC
}

#[derive(Debug, Clone, PartialEq)]
pub enum ImportKind {
    Func,
    Table,
    Memory,
    Global,
    Other(u8),
}

#[derive(Debug, Clone)]
pub struct Import {
    pub module: String,
    pub field: String,
    pub kind: ImportKind,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Limits {
    pub flags: u8,
    pub min: u64,
    pub max: Option<u64>,
}

#[derive(Debug, Default)]
pub struct Module<'a> {
    pub customs: Vec<(&'a str, &'a [u8])>,
    pub imports: Vec<Import>,
    /// (name, kind: 0 func, 1 table, 2 memory, 3 global)
    pub exports: Vec<(String, u8)>,
    pub memories: Vec<Limits>,
}

impl<'a> Module<'a> {
    pub fn custom(&self, name: &str) -> Option<&'a [u8]> {
        self.customs.iter().find(|(n, _)| *n == name).map(|(_, b)| *b)
    }

    pub fn exports_func(&self, name: &str) -> bool {
        self.exports.iter().any(|(n, k)| n == name && *k == 0)
    }
}

struct Reader<'a> {
    b: &'a [u8],
    at: usize,
}

impl<'a> Reader<'a> {
    fn byte(&mut self) -> Result<u8, String> {
        let v = *self.b.get(self.at).ok_or("the module ends early")?;
        self.at += 1;
        Ok(v)
    }

    fn leb(&mut self) -> Result<u64, String> {
        let (mut v, mut shift) = (0u64, 0u32);
        loop {
            let b = self.byte()?;
            if shift >= 64 {
                return Err("a malformed number in the module".into());
            }
            v |= ((b & 0x7f) as u64) << shift;
            if b & 0x80 == 0 {
                return Ok(v);
            }
            shift += 7;
        }
    }

    fn bytes(&mut self, n: usize) -> Result<&'a [u8], String> {
        let end = self.at.checked_add(n).filter(|&e| e <= self.b.len()).ok_or("the module ends early")?;
        let s = &self.b[self.at..end];
        self.at = end;
        Ok(s)
    }

    fn name(&mut self) -> Result<&'a str, String> {
        let n = self.leb()? as usize;
        std::str::from_utf8(self.bytes(n)?).map_err(|_| "a name in the module is not UTF-8".into())
    }

    fn limits(&mut self) -> Result<Limits, String> {
        let flags = self.byte()?;
        let min = self.leb()?;
        let max = if flags & 1 != 0 { Some(self.leb()?) } else { None };
        Ok(Limits { flags, min, max })
    }
}

pub fn parse(bytes: &[u8]) -> Result<Module<'_>, String> {
    if !is_wasm(bytes) {
        return Err("not a WebAssembly module".into());
    }
    let mut r = Reader { b: bytes, at: 8 };
    let mut m = Module::default();
    while r.at < bytes.len() {
        let id = r.byte()?;
        let size = r.leb()? as usize;
        let body = r.bytes(size)?;
        let mut s = Reader { b: body, at: 0 };
        match id {
            0 => {
                let name = s.name()?;
                m.customs.push((name, &body[s.at..]));
            }
            2 => {
                for _ in 0..s.leb()? {
                    let module = s.name()?.to_owned();
                    let field = s.name()?.to_owned();
                    let kind = match s.byte()? {
                        0 => {
                            s.leb()?;
                            ImportKind::Func
                        }
                        1 => {
                            s.byte()?;
                            s.limits()?;
                            ImportKind::Table
                        }
                        2 => {
                            m.memories.push(s.limits()?);
                            ImportKind::Memory
                        }
                        3 => {
                            s.byte()?;
                            s.byte()?;
                            ImportKind::Global
                        }
                        k => return Ok(push_other(m, module, field, k)),
                    };
                    m.imports.push(Import { module, field, kind });
                }
            }
            5 => {
                for _ in 0..s.leb()? {
                    m.memories.push(s.limits()?);
                }
            }
            7 => {
                for _ in 0..s.leb()? {
                    let name = s.name()?.to_owned();
                    let kind = s.byte()?;
                    s.leb()?;
                    m.exports.push((name, kind));
                }
            }
            _ => {}
        }
    }
    Ok(m)
}

/// An import of a kind this reader does not know: kept so the checks refuse it (the rest of the
/// section cannot be read past it).
fn push_other(mut m: Module<'_>, module: String, field: String, k: u8) -> Module<'_> {
    m.imports.push(Import { module, field, kind: ImportKind::Other(k) });
    m
}

#[cfg(test)]
mod tests {
    use super::*;

    fn leb(mut v: u64, out: &mut Vec<u8>) {
        loop {
            let b = (v & 0x7f) as u8;
            v >>= 7;
            if v == 0 {
                out.push(b);
                return;
            }
            out.push(b | 0x80);
        }
    }

    fn section(id: u8, body: &[u8], out: &mut Vec<u8>) {
        out.push(id);
        leb(body.len() as u64, out);
        out.extend_from_slice(body);
    }

    fn name(s: &str, out: &mut Vec<u8>) {
        leb(s.len() as u64, out);
        out.extend_from_slice(s.as_bytes());
    }

    #[test]
    fn reads_sections_imports_exports_and_memory() {
        let mut w = MAGIC.to_vec();
        let mut c = Vec::new();
        name("rfm1", &mut c);
        c.extend_from_slice(br#"{"rfm1":1}"#);
        section(0, &c, &mut w);
        let mut i = vec![1];
        name("wasi_snapshot_preview1", &mut i);
        name("proc_exit", &mut i);
        i.extend_from_slice(&[0, 0]);
        section(2, &i, &mut w);
        section(5, &[1, 1, 128, 1, 128, 1], &mut w); // one memory, 128..128 pages
        let mut e = vec![1];
        name("rfm1_tick", &mut e);
        e.extend_from_slice(&[0, 3]);
        section(7, &e, &mut w);
        let m = parse(&w).unwrap();
        assert_eq!(m.custom("rfm1"), Some(&br#"{"rfm1":1}"#[..]));
        assert_eq!(m.imports[0].field, "proc_exit");
        assert_eq!(m.imports[0].kind, ImportKind::Func);
        assert_eq!(m.memories, vec![Limits { flags: 1, min: 128, max: Some(128) }]);
        assert!(m.exports_func("rfm1_tick"));
        assert!(parse(&w[..w.len() - 2]).is_err(), "a cut module is refused");
        assert!(parse(b"not wasm at all").is_err());
    }
}
