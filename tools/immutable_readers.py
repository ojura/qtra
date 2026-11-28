"""Check the linked uses of an immutable object that has a symbol, before its
readers are given a new copy."""
from __future__ import annotations

import re

import elf_file
from inline_patch import host_relocations
from inline_set import HostImage, HostSymbol

_HEADER = re.compile(r"^([0-9a-f]+) <(.+)>:$")
_INSTRUCTION = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$")
_REG = re.compile(r"%([a-z0-9]+)\b")
_TARGET = re.compile(r"^\s*(?:0x)?([0-9a-f]+)(?:\s*<|\s*$)")
_NORETURN = {"__stack_chk_fail", "__cxa_throw", "_Unwind_Resume",
             "_ZSt17__throw_bad_allocv", "_ZSt20__throw_length_errorPKc"}
_GPR = re.compile(r"r(?:[abcd]x|[sb]p|[sd]i|[89]|1[0-5])$")
_ABSOLUTE = re.compile(r"\$?0x([0-9a-f]+)(?:\(.*\))?$")
# The instructions matched here use general-purpose registers only through
# their explicit operands.
_EXPLICIT = re.compile(r"(?:mov[bwlq]?|mov[sz][bwlq][wlq]|movabs[q]?|movdqu|movdqa|movups|movaps|lea[qwl]?|"
                       r"(?:add|sub|adc|sbb|inc|dec|neg|not|and|or|xor|test|cmp|sh[lr]|sa[lr]|"
                       r"ro[lr]|push|pop|bt|xchg)[bwlq]?|(?:set|cmov)[a-z]+|nop[wql]?|endbr64)$")


def register(name: str) -> str:
    base = name.removeprefix("e").removeprefix("r")
    if base in ("ax", "bx", "cx", "dx", "si", "di", "bp", "sp"):
        return "r" + base
    if re.fullmatch(r"[abcd][lh]", name):
        return "r" + name[0] + "x"
    if name in ("sil", "dil", "bpl", "spl"):
        return "r" + name[:2]
    return re.sub(r"^(r\d+)[dwb]$", r"\1", name)


def operands(text: str) -> list[str]:
    return [s.strip() for s in re.split(r",(?![^()]*\))", text) if s.strip()]


def reads_memory(operation: str, op: list[str], index: int) -> bool:
    if ":" in op[index]:
        return False  # a segment override may change the addressed object
    if re.fullmatch(r"(?:cmp|test)[bwlq]?", operation):
        return True
    return (re.fullmatch(r"mov[bwlq]?|mov[sz][bwlq][wlq]", operation) is not None
            and len(op) == 2 and index == 0 and _REG.fullmatch(op[-1]) is not None)


def evidence(image: HostImage, symbol: HostSymbol, listing: str) -> tuple[list[str], list[str]]:
    """Classify the references to the object's linked x86-64 address.

    Return the sorted names of the functions proven to read the object, and
    the sorted reasons that leave the result uncertain. A RIP-relative load
    identifies its reader directly. When the address is loaded into a
    register, the check follows the control flow until the register is
    overwritten or the address leaves the function. A dereference of the
    register inside the reader counts as a read. A store of the address, a
    call that may use it, and an instruction not recognized by the check are
    not proven reads, and each one makes the result uncertain. A data
    relocation may hand the address to other code, so each relocation that
    takes the object's address is reported as uncertain too. The check covers
    linked references; it does not find addresses computed by arbitrary
    arithmetic.
    """
    owner_of = image.owner_of
    start, end = symbol.address, symbol.address + symbol.size
    uncertain = []
    if not symbol.size:
        uncertain.append("the executable does not record the object's size")
    aliases = {s.name for s in image.symbols if s.kind == "OBJECT" and start <= s.address < end}
    if any(s.dynamic for name in aliases for s in image.lookup(name) if start <= s.address < end):
        uncertain.append("the object is exported and may be read by another linked image")
    if any(s.type == elf_file.SHT_RELR and s.size for s in elf_file.sections(elf_file.read(image.binary))):
        uncertain.append("the host uses packed relative relocations, which this reader check does not inspect")
    for offset, (kind, value) in host_relocations(image).items():
        if ((kind == "address" and start <= value < end) or (kind == "symbol" and value in aliases)):
            uncertain.append(f"data relocation at {offset:#x} takes the object's address")

    instructions = []
    positions = {}
    labels = {}
    references = []
    owner = None
    for line in listing.splitlines():
        if header := _HEADER.match(line):
            owner = int(header[1], 16)
            labels[owner] = header[2]
            continue
        instruction, _, comment = line.partition("#")
        if not (match := _INSTRUCTION.match(instruction)):
            continue
        at, operation, text = int(match[1], 16), match[2], match[3]
        if operation in ("data16", "cs") and (pad := re.fullmatch(r"(?:data16\s+|cs\s+)*(nop[wql]?)\s+(.*)", text)):
            operation, text = pad.groups()
        args = operands(text.split("<", 1)[0])
        target = re.match(r"([0-9a-f]+)\b", text)
        positions[at] = len(instructions)
        instructions.append((at, owner, operation, args, int(target[1], 16) if target else None))
        if (target := _TARGET.match(comment)) and start <= int(target[1], 16) < end:
            references.append(len(instructions) - 1)
        elif any((m := _ABSOLUTE.fullmatch(part)) and "%rip" not in part and start <= int(m[1], 16) < end
                 for part in args):
            uncertain.append(f"instruction at {at:#x} embeds an address in the object")

    def local_reads(index: int, live: str, function: HostSymbol,
                    ancestors: frozenset[int] = frozenset()) -> str | None:
        todo = [index]
        seen = set()
        while todo:
            i = todo.pop()
            if i in seen:
                continue
            seen.add(i)
            if i >= len(instructions):
                return "the address reaches the end of the known function"
            at, owner, operation, args, target = instructions[i]
            part = image.functions_at.get(owner)
            if (not part or not part.address <= at < part.address + part.size
                    or owner_of(part.name) != owner_of(function.name)
                    or (part.address != function.address and image.function(part.name) != part)):
                return f"the address leaves {function.name} at {at:#x}"
            if operation in ("ret", "retq"):
                if live not in {"rdi", "rsi", "rcx", "r8", "r9", "r10", "r11"}:
                    return f"return at {at:#x} can expose %{live}"
                continue
            if operation in ("call", "callq"):
                called = labels.get(target, "")
                if live != "r11" or target not in positions:
                    return f"address is live across a call at {at:#x}"
                if called.endswith("@plt"):
                    # In the SysV AMD64 ABI, r11 is a scratch register and does
                    # not pass an argument, so an external callee does not take
                    # the address from it as an input.
                    if called.removesuffix("@plt") in _NORETURN:
                        continue
                else:
                    # A compiler can pass arguments to a local helper in
                    # registers other than the ABI's argument registers, so the
                    # check follows the helper to prove that it does not use
                    # this register.
                    callee = image.functions_at.get(target)
                    if not callee or target == function.address or target in ancestors:
                        return f"the call at {at:#x} does not have a proven callee"
                    if problem := local_reads(positions[target], live, callee, ancestors | {function.address}):
                        return f"call at {at:#x}: {problem}"
                # Keep tracking the address because the callee can preserve it.
                todo.append(i + 1)
                continue
            if operation in ("ud2", "hlt"):
                continue
            if not (operation.startswith("j") or _EXPLICIT.fullmatch(operation)):
                return f"address is live across unproved instruction {operation} at {at:#x}"
            if operation in ("jrcxz", "jecxz") and live == "rcx":
                return f"branch at {at:#x} tests the address in %{live}"
            # A full register assignment kills the address after evaluating
            # its input. Partial assignments leave part of the address live.
            lhs = _REG.fullmatch(args[-1]) if args else None
            zeroing = (operation.startswith("xor") and len(args) == 2 and args[0] == args[1])
            kills = bool(lhs and register(lhs[1]) == live
                         and (lhs[1] == live or lhs[1] == "e" + live[1:] or lhs[1] == live + "d")
                         and (operation.startswith(("mov", "lea", "pop")) or zeroing))
            for n, arg in enumerate(args):
                if not any(register(r) == live for r in _REG.findall(arg)):
                    continue
                if (kills and (n == len(args) - 1 or zeroing)) or (
                        "(" in arg and (operation.startswith("nop") or (not ancestors and reads_memory(operation, args, n)))):
                    continue
                return f"address escapes or has an unproved use at {at:#x} ({operation})"
            if kills:
                continue
            if operation.startswith(("j", "loop")):
                if target not in positions:
                    return f"unresolved branch at {at:#x} with the address live"
                todo.append(positions[target])
                if operation.startswith("jmp"):
                    continue
            todo.append(i + 1)
        return None

    readers = set()
    for i in references:
        at, owner, operation, args, _ = instructions[i]
        function = image.functions_at.get(owner)
        if not function or not function.address <= at < function.address + function.size:
            uncertain.append(f"instruction at {at:#x} is outside a known function")
            continue
        if (operation in ("lea", "leaq") and len(args) == 2 and "%rip" in args[0]
                and (reg := _REG.fullmatch(args[1])) and _GPR.fullmatch(reg[1]) and reg[1] != "rsp"):
            if problem := local_reads(i + 1, reg[1], function):
                uncertain.append(f"{function.name} takes the address at {at:#x}: {problem}")
                continue
        elif not any("%rip" in arg and reads_memory(operation, args, n) for n, arg in enumerate(args)):
            uncertain.append(f"{function.name} has an unproved {operation} reference at {at:#x}")
            continue
        root = owner_of(function.name)
        entry = image.function(root)
        if entry is None or (root == function.name and entry != function):
            uncertain.append(f"the reader at {at:#x} does not have a unique function symbol: {root}")
            continue
        readers.add(root)
    return sorted(readers), sorted(set(uncertain))
