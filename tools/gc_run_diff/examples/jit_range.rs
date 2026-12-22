//! Inspect the dispatch mix in an interval of a gc_runner --dump-end log.
use std::env;
use std::fs;
use std::process::ExitCode;

#[derive(Debug, PartialEq)]
struct Counts {
    blocks: u64,
    links: u64,
    threaded: Option<u64>,
}

fn snapshot(log: &str, field: u32) -> Result<Counts, String> {
    let marker = format!("Field {field} native ");
    let mut lines = log
        .lines()
        .rev()
        .skip_while(|line| !line.starts_with(&marker));
    let missing = || format!("missing JIT snapshot at field {field}");
    let invalid = || format!("invalid JIT counters at field {field}");
    lines.next().ok_or_else(missing)?;
    let mut row = lines.next().ok_or_else(missing)?;
    let mut threaded = None;
    if let Some(n) = row.strip_prefix("JIT threaded links ") {
        threaded = Some(n.parse().map_err(|_| invalid())?);
        row = lines.next().ok_or_else(missing)?;
    }
    let (blocks, _) = row
        .strip_prefix("JIT calls ")
        .and_then(|s| s.split_once(','))
        .ok_or_else(invalid)?;
    let (_, links) = row.rsplit_once(", native links ").ok_or_else(invalid)?;
    let blocks = blocks.parse().map_err(|_| invalid())?;
    let links = links.parse().map_err(|_| invalid())?;
    if links > blocks || threaded.is_some_and(|n| n > links) {
        return Err(invalid());
    }
    Ok(Counts {
        blocks,
        links,
        threaded,
    })
}

fn interval(log: &str, start: u32, end: u32) -> Result<Counts, String> {
    if start >= end {
        return Err("expected two increasing field numbers".into());
    }
    let a = snapshot(log, start)?;
    let b = snapshot(log, end)?;
    let delta = |x: u64, y: u64| x.checked_sub(y).ok_or("counters decreased");
    let blocks = delta(b.blocks, a.blocks)?;
    let links = delta(b.links, a.links)?;
    let threaded = match (b.threaded, a.threaded) {
        (Some(x), Some(y)) => Some(delta(x, y)?),
        (None, None) => None,
        _ => return Err("inconsistent threaded counters".into()),
    };
    if blocks == 0 || links > blocks || threaded.is_some_and(|n| n > links) {
        return Err("inconsistent or empty JIT interval".into());
    }
    Ok(Counts {
        blocks,
        links,
        threaded,
    })
}

fn run() -> Result<(), String> {
    let args: Vec<_> = env::args_os().skip(1).collect();
    let [file, start, end] = args.as_slice() else {
        return Err("Usage: jit_range <run.log> <warmup-field> <last-field>".into());
    };
    let log = fs::read_to_string(file).map_err(|err| err.to_string())?;
    let field = |s: &std::ffi::OsStr| {
        s.to_str()
            .and_then(|s| s.parse().ok())
            .ok_or("invalid field")
    };
    let c = interval(&log, field(start)?, field(end)?)?;
    println!("{} blocks, {} native links", c.blocks, c.links);
    if let Some(n) = c.threaded {
        println!(
            "{n} threaded links ({:.2}% of blocks), {} blocks outside threaded links",
            100.0 * n as f64 / c.blocks as f64,
            c.blocks - n
        );
    }
    Ok(())
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(err) => {
            eprintln!("{err}");
            ExitCode::FAILURE
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn excludes_warmup_and_ignores_unpaired_final_dump() {
        let log = "JIT calls 11, native links 8\nJIT threaded links 7\nField 5 native 64 polling 0\nJIT calls 16, native links 12\nJIT threaded links 10\nField 10 native 90 polling 2\nJIT calls 999, native links 900\n";
        assert_eq!(
            interval(log, 5, 10).unwrap(),
            Counts {
                blocks: 5,
                links: 4,
                threaded: Some(3)
            }
        );
        assert!(interval(log, 5, 11).is_err());
        assert!(interval(&log.replace("links 10", "links 6"), 5, 10).is_err());
    }

    #[test]
    fn old_logs_have_no_threaded_measurement() {
        let log = "JIT calls 11, native links 8\nField 5 native 64 polling 0\nJIT calls 16, native links 12\nField 10 native 90 polling 2\n";
        assert_eq!(interval(log, 5, 10).unwrap().threaded, None);
    }
}
