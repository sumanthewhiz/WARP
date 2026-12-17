"""Shared pytest configuration for WARP's Python tests (see tests/README.md)."""

import pathlib
import sys

import pytest

TESTS_PYTHON_DIR = pathlib.Path(__file__).parent.resolve()
if str(TESTS_PYTHON_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_PYTHON_DIR))

REPO_ROOT = TESTS_PYTHON_DIR.parent.parent.resolve()


@pytest.fixture(scope="session")
def repo_root() -> pathlib.Path:
    """Absolute path to the repository root."""
    return REPO_ROOT


def pytest_collection_modifyitems(config, items):
    """Marks tests by layer: deterministic (l1) unless they live in eval/ (l3); live tests carry
    their own `live` marker."""
    for item in items:
        path = str(item.fspath)
        if "/eval/" in path or "\\eval\\" in path:
            item.add_marker(pytest.mark.l3)
        else:
            item.add_marker(pytest.mark.l1)
