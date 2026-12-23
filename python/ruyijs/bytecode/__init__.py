"""Offline reader and analysis of SpiderMonkey 160 bytecode recordings."""

from .reader import FormatError, IncompleteTrace, Trace
from .analysis import Analysis, dispatchers

__all__ = ["Analysis", "FormatError", "IncompleteTrace", "Trace", "dispatchers"]
