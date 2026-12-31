"""Validate and inspect the packaged GRUB BIOS runtime."""

from pathlib import Path


def verify_runtime(directory: Path):
    directory = Path(directory)
    if directory.is_symlink() or not directory.is_dir():
        raise ValueError(f"GRUB runtime directory is missing: {directory}")
    for path in directory.iterdir():
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"Unexpected GRUB runtime input: {path}")
    required = {"boot.img", "moddep.lst", "multiboot2.mod"}
    missing = required - {path.name for path in directory.iterdir()}
    if missing:
        names = ", ".join(sorted(missing))
        raise ValueError(f"GRUB runtime is missing required files: {names}")
    return directory


def module_closure(directory: Path, root: str):
    dependency_file = directory / "moddep.lst"
    if dependency_file.is_symlink() or not dependency_file.is_file():
        raise ValueError("Pinned GRUB runtime is missing moddep.lst")
    dependencies = {}
    for line in dependency_file.read_text().splitlines():
        module, separator, required = line.partition(":")
        if separator:
            dependencies[module.strip()] = required.split()

    result = set()
    pending = [root]
    while pending:
        module = pending.pop()
        if module in result:
            continue
        path = directory / f"{module}.mod"
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"Pinned GRUB runtime is missing {module}.mod")
        result.add(module)
        pending.extend(dependencies.get(module, ()))
    return tuple(sorted(result))



