"""Protocol-2 extension registry, code generator, and offline conformance bundle."""

from __future__ import annotations

from pathlib import Path

from .schema_check import (
    REGISTRY_PATH,
    RegistryValidationError,
    bundle_digest,
    compute_bundle_manifest,
    load_registry,
    validate_registry,
    validate_registry_file,
)

BUNDLE_DIR = Path(__file__).resolve().parent

__all__ = [
    "BUNDLE_DIR",
    "REGISTRY_PATH",
    "RegistryValidationError",
    "bundle_digest",
    "compute_bundle_manifest",
    "load_registry",
    "validate_registry",
    "validate_registry_file",
]
