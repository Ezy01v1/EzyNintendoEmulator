mod compare;

use std::ffi::OsString;
use std::ops::RangeInclusive;
use std::path::Path;
use std::process::ExitCode;

use compare::{Comparison, compare_runs, field_number};

const USAGE: &str =
    "Usage: ezy_gc_run_diff <baseline-dir> <candidate-dir> --stem <name> [--dense FIRST LAST]";

struct Arguments<'a> {
    baseline: &'a Path,
    candidate: &'a Path,
    stem: &'a str,
    dense: Option<RangeInclusive<u32>>,
}

fn parse_arguments(args: &[OsString]) -> Result<Arguments<'_>, &'static str> {
    let [baseline, candidate, stem_option, stem, rest @ ..] = args else {
        return Err("expected two run directories and --stem");
    };
    if stem_option != "--stem" {
        return Err("expected --stem after the run directories");
    }
    let stem = stem
        .to_str()
        .filter(|stem| {
            !stem.is_empty()
                && !stem.contains(['/', '\\', ':'])
                && !matches!(*stem, "." | "..")
                && !stem.ends_with(".bmp")
        })
        .ok_or("expected a BMP filename stem without a directory or .bmp extension")?;
    let dense = match rest {
        [] => None,
        [option, first, last] if option == "--dense" => {
            let first = first.to_str().and_then(field_number);
            let last = last.to_str().and_then(field_number);
            match (first, last) {
                (Some(first), Some(last)) if first <= last => Some(first..=last),
                _ => return Err("invalid dense interval; expected 1 <= FIRST <= LAST"),
            }
        }
        _ => return Err("expected --dense FIRST LAST"),
    };
    Ok(Arguments {
        baseline: Path::new(baseline),
        candidate: Path::new(candidate),
        stem,
        dense,
    })
}

fn main() -> ExitCode {
    let args: Vec<_> = std::env::args_os().skip(1).collect();
    if matches!(args.as_slice(), [help] if help == "--help" || help == "-h") {
        println!("{USAGE}");
        return ExitCode::SUCCESS;
    }
    let args = match parse_arguments(&args) {
        Ok(args) => args,
        Err(error) => {
            eprintln!("{error}\n{USAGE}");
            return ExitCode::from(2);
        }
    };
    match compare_runs(args.baseline, args.candidate, args.stem, args.dense) {
        Ok(Comparison::Equal {
            counter_rows,
            periodic_bmps,
            final_bmps,
        }) => {
            println!(
                "Match: {counter_rows} counter rows, {periodic_bmps} periodic BMPs, {final_bmps} final BMPs."
            );
            ExitCode::SUCCESS
        }
        Ok(Comparison::Different { field, details }) => {
            println!("First difference at field {field}");
            for detail in details {
                println!("  {detail}");
            }
            ExitCode::from(1)
        }
        Err(error) => {
            eprintln!("{error}");
            ExitCode::from(2)
        }
    }
}
