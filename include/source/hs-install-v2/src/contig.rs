//! Contiguity pre-check: replicate siw's single-extent first-fit
//! (`find_free_sectors`) against the live geometry BEFORE any metadata
//! remove. Byte-fit (plan_group) is not enough: a nearly-full super
//! interleaved with surviving residents fragments into holes, and siw
//! `create` allocates exactly ONE contiguous extent. Without this gate
//! the engine removes victims first and then dies on `create`, leaving
//! the slot half-built (both slots unbootable).
//!
//! Policy: simulate the exact planned create order on the post-remove
//! geometry. If the KILL set does not place contiguously, the caller
//! escalates to WipeAll (verified the same way); if that still fails,
//! abort with EXIT_IMPOSSIBLE before anything is written.

use std::collections::BTreeSet;
use std::process::Command;

use crate::rebuild::SUPER_BLOCK;

pub const SECTOR: u64 = 512;

#[derive(serde::Deserialize, Clone, Copy)]
pub(crate) struct Device {
    #[serde(default)]
    alignment: u32,
    #[serde(default)]
    alignment_offset: u32,
    #[serde(default)]
    first_sector: u64,
    #[serde(default)]
    size: u64,
}

#[derive(serde::Deserialize, Clone, Copy)]
pub(crate) struct Ext {
    #[serde(default)]
    target_data: u64,
    #[serde(default)]
    sectors: u64,
    #[serde(default)]
    target_source: u32,
    #[serde(default)]
    type_id: u32,
}

#[derive(serde::Deserialize, Clone)]
pub(crate) struct Part {
    #[serde(default)]
    name: String,
    #[serde(default)]
    first_extent: usize,
    #[serde(default)]
    num_extents: usize,
}

#[derive(serde::Deserialize)]
struct Info {
    #[serde(default)]
    devices: Vec<Device>,
    #[serde(default)]
    extents: Vec<Ext>,
    #[serde(default)]
    partitions: Vec<Part>,
}

/// Mirror of siw LpWriter::align_up (byte alignment/offset, sector domain).
fn align_up(v: u64, alignment: u32, alignment_offset: u32) -> Option<u64> {
    if alignment == 0 {
        return Some(v);
    }
    let alignment = alignment as u64;
    let offset = (alignment_offset as u64) % alignment;
    if alignment % SECTOR == 0 && offset % SECTOR == 0 {
        let phys = v.checked_mul(SECTOR)?;
        let rem = phys % alignment;
        let shift = if rem <= offset {
            offset - rem
        } else {
            alignment + offset - rem
        };
        v.checked_add(shift / SECTOR)
    } else {
        let sectors = alignment.saturating_add(SECTOR - 1) / SECTOR;
        if sectors == 0 {
            return Some(v);
        }
        let rem = v.checked_rem(sectors)?;
        if rem == 0 {
            Some(v)
        } else {
            v.checked_add(sectors.checked_sub(rem)?)
        }
    }
}

/// Mirror of siw LpWriter::find_free_sectors (single device, linear only).
fn find_free(
    used: &[(u64, u64)],
    first: u64,
    alignment: u32,
    alignment_offset: u32,
    limit: u64,
    need: u64,
) -> Option<u64> {
    if need == 0 {
        return None;
    }
    let mut cand = align_up(first, alignment, alignment_offset)?;
    for &(start, end) in used {
        if cand.saturating_add(need) <= start {
            return if cand.saturating_add(need) <= limit {
                Some(cand)
            } else {
                None
            };
        }
        if end > cand {
            cand = align_up(end, alignment, alignment_offset)?;
        }
    }
    if cand.saturating_add(need) <= limit {
        Some(cand)
    } else {
        None
    }
}

fn largest_hole(
    used: &[(u64, u64)],
    first: u64,
    alignment: u32,
    alignment_offset: u32,
    limit: u64,
) -> u64 {
    let mut best = 0u64;
    let mut cand = match align_up(first, alignment, alignment_offset) {
        Some(c) => c,
        None => return 0,
    };
    for &(start, end) in used {
        if start > cand {
            best = best.max(start.saturating_sub(cand));
        }
        if end > cand {
            cand = match align_up(end, alignment, alignment_offset) {
                Some(c) => c,
                None => return best,
            };
        }
    }
    best.max(limit.saturating_sub(cand))
}

/// Pure simulation: `remove` = LP names about to be deleted, `creates` =
/// (name, bytes) in the exact order the engine will create them.
/// Ok = every create places; Err names the first unplaceable partition.
pub(crate) fn simulate(
    devices: &[Device],
    extents: &[Ext],
    partitions: &[Part],
    remove: &BTreeSet<String>,
    creates: &[(String, u64)],
) -> Result<(), String> {
    let dev = devices.first().ok_or_else(|| "contig: no device geometry".to_string())?;
    if devices.len() > 1 {
        return Err("contig: split super not modeled, refusing".to_string());
    }
    if dev.size == 0 {
        return Err("contig: zero super size".to_string());
    }
    let limit = dev.size / SECTOR;
    // Extent indices owned by victims are free after removal.
    let mut victim_ext: BTreeSet<usize> = BTreeSet::new();
    for p in partitions {
        if remove.contains(&p.name) {
            for i in p.first_extent..p.first_extent.saturating_add(p.num_extents) {
                victim_ext.insert(i);
            }
        }
    }
    let mut used: Vec<(u64, u64)> = Vec::new();
    for (i, e) in extents.iter().enumerate() {
        if victim_ext.contains(&i) {
            continue;
        }
        if e.target_source != 0 || e.type_id != 0 {
            continue;
        }
        used.push((e.target_data, e.target_data.saturating_add(e.sectors)));
    }
    used.sort();
    for (name, size) in creates {
        if *size == 0 {
            continue; // extent-less placeholder, no space needed
        }
        let need = size.div_ceil(SECTOR);
        match find_free(&used, dev.first_sector, dev.alignment, dev.alignment_offset, limit, need)
        {
            Some(c) => used.push((c, c.saturating_add(need))),
            None => {
                let mut u = used.clone();
                u.sort();
                let hole = largest_hole(&u, dev.first_sector, dev.alignment, dev.alignment_offset, limit);
                return Err(format!(
                    "contiguity: {name} ({} MB) needs one contiguous extent, largest hole is {} MB",
                    size / 1_000_000,
                    hole.saturating_mul(SECTOR) / 1_000_000
                ));
            }
        }
        used.sort();
    }
    Ok(())
}

/// Load live geometry (metadata slot 0; slot 1 mirrors it) and simulate.
/// Fail closed on unreadable geometry: refusing is safer than removing
/// victims blind.
pub fn check(
    siw: &str,
    remove: &BTreeSet<String>,
    creates: &[(String, u64)],
) -> Result<(), String> {
    let out = Command::new(siw)
        .args(["info", "-f", "json", "-s", "0", SUPER_BLOCK])
        .output()
        .map_err(|e| format!("contig: siw info spawn: {e}"))?;
    if !out.status.success() {
        return Err(format!(
            "contig: siw info failed: {}",
            String::from_utf8_lossy(&out.stderr).trim()
        ));
    }
    let info: Info =
        serde_json::from_slice(&out.stdout).map_err(|e| format!("contig: siw json: {e}"))?;
    simulate(&info.devices, &info.extents, &info.partitions, remove, creates)
}

#[cfg(test)]
mod tests {
    use super::*;

    const ALIGN: u32 = 524288;
    const OFF: u32 = 106496;
    const FIRST: u64 = 2048;
    const SUPER: u64 = 8531214336;

    // Shiba post-failure shape: 3 survivors + 3 half-built _b.
    // Survivor extents (target_data sectors, len sectors).
    fn shiba_devices() -> Vec<Device> {
        vec![Device { alignment: ALIGN, alignment_offset: OFF, first_sector: FIRST, size: SUPER }]
    }
    fn shiba_extents() -> Vec<Ext> {
        vec![
            Ext { target_data: 4071632, sectors: 22928, target_source: 0, type_id: 0 }, // system_dlkm_a
            Ext { target_data: 13799632, sectors: 2016992, target_source: 0, type_id: 0 }, // vendor_a
            Ext { target_data: 15816912, sectors: 48608, target_source: 0, type_id: 0 }, // vendor_dlkm_a
            Ext { target_data: 2256, sectors: 2238432, target_source: 0, type_id: 0 }, // system_b
            Ext { target_data: 2240720, sectors: 22928, target_source: 0, type_id: 0 }, // system_dlkm_b
            Ext { target_data: 4095184, sectors: 2266632, target_source: 0, type_id: 0 }, // system_ext_b
        ]
    }
    fn shiba_parts() -> Vec<Part> {
        let names = [
            "system_dlkm_a",
            "vendor_a",
            "vendor_dlkm_a",
            "system_b",
            "system_dlkm_b",
            "system_ext_b",
        ];
        names
            .iter()
            .enumerate()
            .map(|(i, n)| Part { name: n.to_string(), first_extent: i, num_extents: 1 })
            .collect()
    }
    fn creates() -> Vec<(String, u64)> {
        vec![
            ("system_b".into(), 1146077184),
            ("system_dlkm_b".into(), 11739136),
            ("system_ext_b".into(), 1160515584),
            ("product_b".into(), 3831771136),
            ("vendor_b".into(), 899678208),
            ("vendor_dlkm_b".into(), 25165824),
        ]
    }

    #[test]
    fn kill_set_does_not_place_product() {
        // Retry state: drop the 3 half-built _b, keep survivors.
        let remove: BTreeSet<String> =
            ["system_b", "system_dlkm_b", "system_ext_b"].iter().map(|s| s.to_string()).collect();
        let r = simulate(&shiba_devices(), &shiba_extents(), &shiba_parts(), &remove, &creates());
        assert!(r.is_err(), "expected product_b to fail, got {r:?}");
        assert!(r.unwrap_err().contains("product_b"));
    }

    #[test]
    fn wipe_all_places_everything() {
        let remove: BTreeSet<String> = shiba_parts().iter().map(|p| p.name.clone()).collect();
        assert!(simulate(&shiba_devices(), &shiba_extents(), &shiba_parts(), &remove, &creates()).is_ok());
    }

    #[test]
    fn align_up_matches_siw_shape() {
        // First candidate: sector 2048 -> phys 1048576, rem vs 524288:
        // rem 0 <= off 106496 -> shift 106496 bytes = 208 sectors.
        assert_eq!(align_up(2048, ALIGN, OFF), Some(2256));
    }
}
