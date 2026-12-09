use grep_matcher::Matcher as _;
use grep_regex::{RegexMatcher, RegexMatcherBuilder};
use ignore::gitignore::{Gitignore, GitignoreBuilder};
use ignore::overrides::{Override, OverrideBuilder};
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::path::Path;
use std::{ptr, slice, str};

const MAX_PATTERN_BYTES: usize = 4096;
const MAX_PATH_BYTES: usize = 128 * 1024;
const MAX_LINE_BYTES: usize = 4 * 1024 * 1024;
const MAX_RULE_BYTES: usize = 64 * 1024;
const MAX_RULES: usize = 512;
const MAX_REGEX_BYTES: usize = 4 * 1024 * 1024;
const INVALID: i32 = -1;
const NO_MATCH: i32 = 0;
const INCLUDE: i32 = 1;
const EXCLUDE: i32 = 2;

/// All filesystem access stays with the caller. This only stores compiled patterns.
pub struct QueryMatcher {
    paths: Override,
    regex: Option<RegexMatcher>,
}

pub struct QueryIgnore {
    rules: Gitignore,
    has_invalid_rules: bool,
}

fn compiled_glob(pattern: &str) -> Result<Override, String> {
    let mut builder = OverrideBuilder::new(".");
    builder.add(pattern).map_err(|error| error.to_string())?;
    builder.build().map_err(|error| error.to_string())
}

fn validate_include(pattern: &str) -> Result<(), String> {
    if pattern.trim().is_empty() || pattern.starts_with('!') {
        return Err("Include must be one positive file glob.".into());
    }
    let mut escaped = false;
    let mut character_class = false;
    let mut braces = 0usize;
    for ch in pattern.chars() {
        if escaped {
            escaped = false;
        } else if ch == '\\' {
            escaped = true;
        } else if character_class {
            if ch == ']' {
                character_class = false;
            }
        } else {
            match ch {
                '[' => character_class = true,
                '{' => braces += 1,
                '}' => braces = braces.saturating_sub(1),
                ',' if braces == 0 => {
                    return Err("Use one include glob, with {a,b} for alternatives.".into());
                }
                _ => {}
            }
        }
    }
    Ok(())
}

fn build_matcher(kind: u32, pattern: &str, include: &str) -> Result<QueryMatcher, String> {
    if pattern.is_empty() || pattern.contains('\0') || include.contains('\0') {
        return Err("Enter a nonempty query pattern.".into());
    }
    match kind {
        0 if include.is_empty() && !pattern.trim().is_empty() => Ok(QueryMatcher {
            paths: compiled_glob(pattern)?,
            regex: None,
        }),
        1 => {
            let paths = if include.is_empty() {
                Override::empty()
            } else {
                validate_include(include)?;
                compiled_glob(include)?
            };
            let regex = RegexMatcherBuilder::new()
                .line_terminator(Some(b'\n'))
                .size_limit(MAX_REGEX_BYTES)
                .dfa_size_limit(MAX_REGEX_BYTES)
                .build(pattern)
                .map_err(|error| error.to_string())?;
            Ok(QueryMatcher {
                paths,
                regex: Some(regex),
            })
        }
        _ => Err("Invalid workspace pattern mode or filter.".into()),
    }
}

fn build_ignore(directory: &str, text: &str) -> Result<QueryIgnore, String> {
    let mut builder = GitignoreBuilder::new(directory);
    // Match ripgrep's handling of a UTF-8 BOM in an ignore file.
    let text = text.strip_prefix('\u{feff}').unwrap_or(text);
    let mut rules = 0;
    let mut has_invalid_rules = false;
    for line in text.lines() {
        if !line.starts_with('#') && !line.trim().is_empty() {
            rules += 1;
            if rules > MAX_RULES {
                return Err("Ignore file contains more than 512 rules.".into());
            }
        }
        has_invalid_rules |= builder.add_line(None, line).is_err();
    }
    builder
        .build()
        .map(|rules| QueryIgnore {
            rules,
            has_invalid_rules,
        })
        .map_err(|error| error.to_string())
}

fn decision<T>(matched: ignore::Match<T>) -> i32 {
    match matched {
        ignore::Match::None => NO_MATCH,
        ignore::Match::Whitelist(_) => INCLUDE,
        ignore::Match::Ignore(_) => EXCLUDE,
    }
}

// The caller owns and retains the buffers until a call returns. Null is permitted
// for an empty buffer. No input buffer is retained in a matcher.
unsafe fn bytes<'a>(data: *const u8, size: usize, capacity: usize) -> Result<&'a [u8], String> {
    if size > capacity || (data.is_null() && size != 0) {
        return Err("Workspace query input exceeds its size limit.".into());
    }
    if size == 0 {
        return Ok(&[]);
    }
    Ok(unsafe { slice::from_raw_parts(data, size) })
}

unsafe fn utf8<'a>(data: *const u8, size: usize, capacity: usize) -> Result<&'a str, String> {
    let input = unsafe { bytes(data, size, capacity)? };
    str::from_utf8(input).map_err(|_| "Workspace query input has invalid UTF-8.".into())
}

fn construct<T>(
    error: *mut u8,
    capacity: usize,
    compile: impl FnOnce() -> Result<T, String>,
) -> *mut T {
    let diagnosis = match catch_unwind(AssertUnwindSafe(compile)) {
        Ok(Ok(matcher)) => return Box::into_raw(Box::new(matcher)),
        Ok(Err(diagnosis)) => diagnosis,
        Err(_) => "Workspace matcher failed during compilation.".into(),
    };
    if !error.is_null() && capacity != 0 {
        let mut end = diagnosis.len().min(capacity - 1);
        while !diagnosis.is_char_boundary(end) {
            end -= 1;
        }
        unsafe {
            ptr::copy_nonoverlapping(diagnosis.as_ptr(), error, end);
            *error.add(end) = 0;
        }
    }
    ptr::null_mut()
}

#[unsafe(no_mangle)]
unsafe extern "C" fn loom_workspace_matcher_create(
    kind: u32,
    pattern: *const u8,
    pattern_size: usize,
    include: *const u8,
    include_size: usize,
    error: *mut u8,
    error_capacity: usize,
) -> *mut QueryMatcher {
    construct(error, error_capacity, || {
        let pattern = unsafe { utf8(pattern, pattern_size, MAX_PATTERN_BYTES)? };
        let include = unsafe { utf8(include, include_size, MAX_PATTERN_BYTES)? };
        build_matcher(kind, pattern, include)
    })
}

#[unsafe(no_mangle)]
unsafe extern "C" fn loom_workspace_ignore_create(
    directory: *const u8,
    directory_size: usize,
    rules: *const u8,
    rule_size: usize,
    error: *mut u8,
    error_capacity: usize,
) -> *mut QueryIgnore {
    construct(error, error_capacity, || {
        let directory = unsafe { utf8(directory, directory_size, MAX_PATH_BYTES)? };
        let rules = unsafe { utf8(rules, rule_size, MAX_RULE_BYTES)? };
        build_ignore(directory, rules)
    })
}

#[unsafe(no_mangle)]
unsafe extern "C" fn loom_workspace_matcher_drop(matcher: *mut QueryMatcher) {
    if !matcher.is_null() {
        drop(unsafe { Box::from_raw(matcher) });
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn loom_workspace_ignore_drop(matcher: *mut QueryIgnore) {
    if !matcher.is_null() {
        drop(unsafe { Box::from_raw(matcher) });
    }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn loom_workspace_ignore_has_invalid_rules(matcher: *const QueryIgnore) -> u8 {
    u8::from(unsafe { matcher.as_ref() }.is_some_and(|matcher| matcher.has_invalid_rules))
}

fn match_path(path: *const u8, size: usize, decide: impl FnOnce(&Path) -> i32) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        unsafe { utf8(path, size, MAX_PATH_BYTES) }
            .map(|path| decide(Path::new(path)))
            .unwrap_or(INVALID)
    }))
    .unwrap_or(INVALID)
}

#[unsafe(no_mangle)]
unsafe extern "C" fn loom_workspace_matcher_path(
    matcher: *const QueryMatcher,
    path: *const u8,
    size: usize,
    directory: u8,
) -> i32 {
    let Some(matcher) = (unsafe { matcher.as_ref() }) else {
        return INVALID;
    };
    match_path(path, size, |path| {
        decision(matcher.paths.matched(path, directory != 0))
    })
}

#[unsafe(no_mangle)]
unsafe extern "C" fn loom_workspace_ignore_path(
    matcher: *const QueryIgnore,
    path: *const u8,
    size: usize,
    directory: u8,
) -> i32 {
    let Some(matcher) = (unsafe { matcher.as_ref() }) else {
        return INVALID;
    };
    match_path(path, size, |path| {
        decision(matcher.rules.matched(path, directory != 0))
    })
}

#[unsafe(no_mangle)]
unsafe extern "C" fn loom_workspace_matcher_first(
    matcher: *const QueryMatcher,
    line: *const u8,
    size: usize,
    start: *mut usize,
    end: *mut usize,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        let Some(matcher) =
            (unsafe { matcher.as_ref() }).and_then(|matcher| matcher.regex.as_ref())
        else {
            return INVALID;
        };
        let Ok(input) = (unsafe { bytes(line, size, MAX_LINE_BYTES) }) else {
            return INVALID;
        };
        match matcher.find(input) {
            Ok(Some(found)) if !start.is_null() && !end.is_null() => {
                unsafe {
                    *start = found.start();
                    *end = found.end();
                }
                INCLUDE
            }
            Ok(None) => NO_MATCH,
            _ => INVALID,
        }
    }))
    .unwrap_or(INVALID)
}
