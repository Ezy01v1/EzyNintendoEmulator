use std::collections::{BTreeMap, BTreeSet};
use std::fs::{self, File};
use std::io::{self, Read};
use std::ops::RangeInclusive;
use std::path::{Path, PathBuf};

pub enum Comparison {
    Equal {
        counter_rows: usize,
        periodic_bmps: usize,
        final_bmps: usize,
    },
    Different {
        field: u32,
        details: Vec<String>,
    },
}

#[derive(Default)]
struct Artifacts {
    counter_row: Option<String>,
    periodic_bmp: Option<PathBuf>,
    final_bmp: Option<PathBuf>,
}

impl Artifacts {
    fn has_bmp(&self) -> bool {
        self.periodic_bmp.is_some() || self.final_bmp.is_some()
    }
}

pub fn field_number(text: &str) -> Option<u32> {
    if !text.bytes().all(|byte| byte.is_ascii_digit()) {
        return None;
    }
    text.parse().ok().filter(|&field| field > 0)
}

fn path_error(path: &Path, error: io::Error) -> io::Error {
    io::Error::new(error.kind(), format!("{}: {error}", path.display()))
}

fn invalid(path: &Path, message: impl Into<String>) -> io::Error {
    path_error(
        path,
        io::Error::new(io::ErrorKind::InvalidData, message.into()),
    )
}

fn read_run(directory: &Path, stem: &str) -> io::Result<BTreeMap<u32, Artifacts>> {
    let log_path = directory.join("run.log");
    let log = fs::read_to_string(&log_path).map_err(|error| path_error(&log_path, error))?;
    let mut fields: BTreeMap<u32, Artifacts> = BTreeMap::new();
    for (index, line) in log.trim_start_matches('\u{feff}').lines().enumerate() {
        if line.starts_with("Stopped after ") {
            return Err(invalid(&log_path, line));
        }
        let Some(row) = line.strip_prefix("field ") else {
            continue;
        };
        let field = row
            .split_once(": instructions ")
            .and_then(|(field, stats)| {
                stats.split_ascii_whitespace().next()?.parse::<u64>().ok()?;
                field_number(field)
            })
            .ok_or_else(|| {
                invalid(
                    &log_path,
                    format!("invalid counter row on line {}", index + 1),
                )
            })?;
        let entry = fields.entry(field).or_default();
        if entry.counter_row.is_some() {
            return Err(invalid(
                &log_path,
                format!("duplicate counter row at field {field}"),
            ));
        }
        entry.counter_row = Some(line.to_owned());
    }
    let mut final_bmp = None;
    let final_name = format!("{stem}.bmp");
    let periodic_prefix = format!("{stem}_");

    for entry in fs::read_dir(directory).map_err(|error| path_error(directory, error))? {
        let entry = entry.map_err(|error| path_error(directory, error))?;
        let name = entry.file_name();
        let Some(name) = name.to_str() else {
            continue;
        };
        if name == final_name {
            final_bmp = Some(entry.path());
            continue;
        }
        let Some(number) = name
            .strip_prefix(&periodic_prefix)
            .and_then(|suffix| suffix.strip_suffix(".bmp"))
        else {
            continue;
        };
        if number.is_empty() || !number.bytes().all(|byte| byte.is_ascii_digit()) {
            continue;
        }
        let field = field_number(number)
            .ok_or_else(|| invalid(&entry.path(), "invalid capture field number"))?;
        let slot = &mut fields.entry(field).or_default().periodic_bmp;
        if slot.is_some() {
            return Err(invalid(
                &entry.path(),
                format!("duplicate periodic BMP at field {field}"),
            ));
        }
        *slot = Some(entry.path());
    }
    if let Some(path) = final_bmp {
        let last = fields
            .last_entry()
            .ok_or_else(|| invalid(&path, "no recorded field for the final BMP"))?;
        last.into_mut().final_bmp = Some(path);
    }
    Ok(fields)
}

struct Bmp<'a> {
    path: &'a Path,
    file: File,
    size: u64,
}

fn open_bmp(path: &Path) -> io::Result<Bmp<'_>> {
    let file = File::open(path).map_err(|error| path_error(path, error))?;
    let metadata = file.metadata().map_err(|error| path_error(path, error))?;
    if !metadata.is_file() || metadata.len() == 0 {
        return Err(invalid(path, "expected a nonempty BMP file"));
    }
    Ok(Bmp {
        path,
        file,
        size: metadata.len(),
    })
}

fn same_bytes(mut baseline: Bmp<'_>, mut candidate: Bmp<'_>) -> io::Result<bool> {
    let mut remaining = baseline.size;
    if remaining != candidate.size {
        return Ok(false);
    }

    let mut left = [0; 16 * 1024];
    let mut right = [0; 16 * 1024];
    while remaining > 0 {
        let length = remaining.min(left.len() as u64) as usize;
        baseline
            .file
            .read_exact(&mut left[..length])
            .map_err(|error| path_error(baseline.path, error))?;
        candidate
            .file
            .read_exact(&mut right[..length])
            .map_err(|error| path_error(candidate.path, error))?;
        if left[..length] != right[..length] {
            return Ok(false);
        }
        remaining -= length as u64;
    }
    Ok(true)
}

fn check_artifact<T>(
    baseline: Option<T>,
    candidate: Option<T>,
    label: &str,
    required: bool,
    details: &mut Vec<String>,
    difference: impl FnOnce(T, T) -> io::Result<Option<String>>,
) -> io::Result<usize> {
    let missing = match (baseline, candidate) {
        (Some(left), Some(right)) => {
            if let Some(message) = difference(left, right)? {
                details.push(message);
            }
            return Ok(1);
        }
        (None, Some(_)) => "baseline",
        (Some(_), None) => "candidate",
        (None, None) if required => "both runs",
        (None, None) => return Ok(0),
    };
    details.push(format!("{label} missing in {missing}"));
    Ok(0)
}

fn check_bmp(
    baseline: Option<&Path>,
    candidate: Option<&Path>,
    label: &str,
    required: bool,
    details: &mut Vec<String>,
) -> io::Result<usize> {
    let baseline = baseline.map(open_bmp).transpose()?;
    let candidate = candidate.map(open_bmp).transpose()?;
    check_artifact(
        baseline,
        candidate,
        label,
        required,
        details,
        |baseline, candidate| {
            let baseline_path = baseline.path;
            let candidate_path = candidate.path;
            Ok((!same_bytes(baseline, candidate)?).then(|| {
                format!(
                    "{label} differs\n    baseline: {}\n    candidate: {}",
                    baseline_path.display(),
                    candidate_path.display()
                )
            }))
        },
    )
}

pub fn compare_runs(
    baseline: &Path,
    candidate: &Path,
    stem: &str,
    dense: Option<RangeInclusive<u32>>,
) -> io::Result<Comparison> {
    let baseline = read_run(baseline, stem)?;
    let candidate = read_run(candidate, stem)?;
    let require_every_field = dense.is_some();
    let fields: Box<dyn Iterator<Item = u32>> = if let Some(range) = dense {
        Box::new(range)
    } else {
        if !baseline
            .values()
            .chain(candidate.values())
            .any(Artifacts::has_bmp)
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("No BMP captures named {stem}.bmp or {stem}_<field>.bmp in either run"),
            ));
        }
        let recorded = baseline
            .keys()
            .chain(candidate.keys())
            .copied()
            .collect::<BTreeSet<_>>();
        Box::new(recorded.into_iter())
    };

    let mut counter_rows = 0;
    let mut periodic_bmps = 0;
    let mut final_bmps = 0;
    let empty = Artifacts::default();
    for field in fields {
        let left = baseline.get(&field).unwrap_or(&empty);
        let right = candidate.get(&field).unwrap_or(&empty);
        let mut details = Vec::new();
        counter_rows +=
            check_artifact(
                left.counter_row.as_deref(),
                right.counter_row.as_deref(),
                "counter row",
                require_every_field,
                &mut details,
                |baseline, candidate| {
                    Ok((baseline != candidate).then(|| format!(
                    "counter row differs\n    baseline: {baseline}\n    candidate: {candidate}"
                )))
                },
            )?;
        periodic_bmps += check_bmp(
            left.periodic_bmp.as_deref(),
            right.periodic_bmp.as_deref(),
            "periodic BMP",
            require_every_field,
            &mut details,
        )?;
        final_bmps += check_bmp(
            left.final_bmp.as_deref(),
            right.final_bmp.as_deref(),
            "final BMP",
            false,
            &mut details,
        )?;
        if !details.is_empty() {
            return Ok(Comparison::Different { field, details });
        }
    }
    Ok(Comparison::Equal {
        counter_rows,
        periodic_bmps,
        final_bmps,
    })
}
