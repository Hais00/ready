// SPDX-License-Identifier: GPL-3.0-only
//! Rendering errors returned to the Metal caller. The translator's general
//! Display includes entry points and source locations. Never forward either.
use super::rt;
use metal2vulkan::error::{Error, Feature, Needs};

fn intrinsic(symbol: &str) -> Option<&str> {
    if symbol.len() > 112 || !(symbol.starts_with("air.") || symbol.starts_with("llvm.")) {
        return None;
    }
    symbol
        .split('.')
        .all(|word| {
            !word.is_empty() && word.bytes().all(|c| c.is_ascii_alphanumeric() || c == b'_')
        })
        .then_some(symbol)
}

fn translation(error: &Error) -> String {
    match error {
        Error::Unsupported(why) => {
            // The pinned Feature and Cause enums contain only structural
            // types and numbers, never symbol names or source locations.
            let need = match why.needs {
                Needs::AnyOf(_) => "device-capability",
                Needs::NotImplemented => "translator",
                Needs::NotRepresentable => "unrepresentable",
                _ => "unknown",
            };
            let mut reason = format!("unsupported {:?} ({need})", why.feature);
            if let Some(cause) = &why.cause {
                reason.push_str(&format!(" {cause}"));
            }
            if matches!(
                why.feature,
                Feature::UnknownIntrinsic | Feature::Lowering(_)
            ) {
                if let Some(symbol) = &why.symbol {
                    if let Some(name) = intrinsic(&symbol.to_string()) {
                        reason.push(' ');
                        reason.push_str(name);
                    }
                }
            }
            reason
        }
        Error::NeedsInput(_) => "missing pipeline input".into(),
        Error::InvalidInput(_) => "invalid shader input".into(),
        Error::InvalidDescriptor(_) => "invalid pipeline descriptor".into(),
        Error::LimitExceeded(_) => "translation limit exceeded".into(),
        Error::Budget(_) => "translation timed out".into(),
        Error::Cancelled => "translation cancelled".into(),
        Error::Internal(_) => "internal translation failure".into(),
        _ => "translation rejected".into(),
    }
}

pub(super) fn describe(op: u32, error: &(dyn std::error::Error + 'static)) -> String {
    let source =
        if let Some(rt::Error::Translation { error, .. }) = error.downcast_ref::<rt::Error>() {
            Some(error)
        } else {
            error.downcast_ref::<Error>()
        };
    if let Some(source) = source {
        return format!("Metal translation op={op} {}", translation(source));
    }
    error.to_string()
}

#[cfg(test)]
mod tests {
    use super::*;
    use metal2vulkan::error::{DiagName, Unsupported};

    #[test]
    fn strip_guest_entry_points_and_callees() {
        let refusal = |name| {
            Error::Unsupported(
                Unsupported::not_implemented(Feature::UnknownIntrinsic).naming(DiagName::new(name)),
            )
        };
        let err = rt::Error::Translation {
            error: refusal("private_function"),
            functions: vec!["private_entry".into()].into_boxed_slice(),
        };
        let report = describe(9, &err);
        assert!(report.contains("op=9 unsupported UnknownIntrinsic"));
        assert!(!report.contains("private"));
        assert!(describe(9, &refusal("air.sample_2d.f32")).ends_with("air.sample_2d.f32"));
        assert!(!describe(9, &refusal("llvm.foo\nother")).contains("other"));
        assert_eq!(intrinsic("air..f32"), None);
        assert_eq!(intrinsic("llvm.instruction/name"), None);
        assert_eq!(intrinsic("metal.some_entry"), None);
    }
}
