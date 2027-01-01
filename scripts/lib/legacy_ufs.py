"""Geometry fixture for archived 26C5035r XML/SHNGDATA packages and their tests."""
from ufs_layout import EFI_BLOCKS, LOG_BLOCKS, ROOT_BLOCKS, Layout

FULL = Layout(total=31_246_336, efi_blocks=EFI_BLOCKS, root_blocks=ROOT_BLOCKS, log_blocks=LOG_BLOCKS)
