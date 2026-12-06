"""Bounded scheduler with dynamic partial-order reduction and an exhaustive oracle."""

from dataclasses import dataclass, replace
from functools import cache


READERS = 2
WRITES = 4
DONE = 12
WAKE = (3, 0)
NAMES = ("cpu0", "cpu1", "writer", "broker")


@dataclass(frozen=True, slots=True)
class State:
    pc: tuple = (0, 0)
    available: int = 3
    pages: tuple = (0, 0)
    lock: int = -1
    gate: bool = False
    ready: int = 0
    waiters: int = 0
    epoch: int = 0
    prepared: bool = False
    versions: tuple = (0, -1, -1)
    seen: tuple = (-1, -1)
    advertised: tuple = (-1, -1)
    result: tuple = (-1, -1)


def put(values, index, value):
    return values[:index] + (value,) + values[index+1:]


def enabled(s, mutant):
    actions = []
    for cpu, pc in enumerate(s.pc):
        if pc in (0, 9) and s.lock != -1:
            continue
        if pc == 4 or pc == DONE:
            continue
        actions.append((cpu, pc))
    if s.epoch < WRITES:
        next_epoch = s.epoch + 1
        safe = next_epoch < 3 or next_epoch - 3 not in s.advertised
        if s.prepared or safe or mutant == "ignore grace period":
            actions.append((2, int(s.prepared)))
    if not s.gate:
        actions.append(WAKE)
    for cpu, pc in enumerate(s.pc):
        if pc == 4 and (s.ready & (1 << cpu)):
            actions.append((3, cpu+1))
    return tuple(actions)


def step(s, action, mutant):
    cpu, op = action
    if action == WAKE:
        wakes = 0 if mutant == "lose wake" else s.waiters
        return replace(s, gate=True, ready=s.ready | wakes, waiters=s.waiters & ~wakes)
    if cpu == 3:
        task = op-1
        assert s.gate and not (s.waiters & (1 << task)), "dispatch before futex wake"
        return replace(s, ready=s.ready & ~(1 << task), pc=put(s.pc, task, 5))
    if cpu == 2:
        next_epoch = s.epoch+1
        if op:
            return replace(s, epoch=next_epoch, prepared=False)
        return replace(s, prepared=True, versions=put(s.versions, next_epoch % 3, next_epoch))

    next_pc = put(s.pc, cpu, op+1)
    bit = 1 << cpu
    if op in (0, 9):
        assert s.lock == -1, "PMM double lock owner"
        return replace(s, pc=next_pc, lock=cpu)
    if op == 1:
        assert s.lock == cpu and s.available, "PMM allocation without lock or free page"
        page = 1 if mutant == "reuse allocated page" else s.available & -s.available
        assert page & s.available and page not in s.pages, "duplicate allocation"
        return replace(s, pc=next_pc, available=s.available ^ page, pages=put(s.pages, cpu, page))
    if op in (2, 11):
        assert s.lock == cpu, "wrong PMM unlock owner"
        return replace(s, pc=next_pc, lock=-1)
    if op == 3:
        return replace(s, pc=next_pc, ready=s.ready | (bit if s.gate else 0),
                       waiters=s.waiters | (0 if s.gate else bit))
    if op == 5:
        return replace(s, pc=next_pc, seen=put(s.seen, cpu, s.epoch))
    if op == 6:
        return replace(s, pc=next_pc, advertised=put(s.advertised, cpu, s.seen[cpu]))
    if op == 7:
        if s.seen[cpu] != s.epoch:
            next_pc = s.pc[:cpu] + (5,) + s.pc[cpu+1:]
        return replace(s, pc=next_pc)
    if op == 8:
        assert s.advertised[cpu] == s.seen[cpu], "reader lost its RCU slot"
        assert s.versions[s.seen[cpu] % 3] == s.seen[cpu], "RCU reclaimed an active snapshot"
        return replace(s, pc=next_pc, advertised=put(s.advertised, cpu, -1),
                       result=put(s.result, cpu, s.seen[cpu]))
    assert op == 10 and s.lock == cpu, "free without PMM ownership"
    page = s.pages[cpu]
    assert page and not s.available & page, "duplicate free"
    return replace(s, pc=next_pc, available=s.available | page, pages=put(s.pages, cpu, 0))


def terminal(state):
    assert state.pc == (DONE, DONE), "deadlock: unfinished worker"
    assert state.epoch == WRITES and not state.prepared and state.gate, "unfinished publisher"
    assert (state.available, state.pages, state.lock) == (3, (0, 0), -1), "PMM leak"
    assert not (state.ready or state.waiters) and state.advertised == (-1, -1), "queue or reader leak"


def check(reduced, mutant=None, *, initial=State(), enabled_fn=enabled,
          step_fn=step, terminal_fn=terminal, actor_names=NAMES):
    outcomes = set()
    visited = set()
    steps = 0
    path = []

    @cache
    def moves(state):
        return enabled_fn(state, mutant)

    @cache
    def transition(state, action):
        return step_fn(state, action, mutant)

    def independent(state, a, b, left):
        if a[0] == b[0]:
            return False
        try:
            right = transition(state, b)
            return (b in moves(left) and a in moves(right) and
                    transition(left, b) == transition(right, a))
        except AssertionError:
            return False

    def explore(state, sleep):
        nonlocal steps
        if (state, sleep) in visited:
            return
        visited.add((state, sleep))
        actions = moves(state)
        if not actions:
            terminal_fn(state)
            outcomes.add(state.result)
            return
        local = set(sleep)
        for action in actions:
            if action in local:
                continue
            path.append(action)
            steps += 1
            successor = transition(state, action)
            next_sleep = frozenset(old for old in local if independent(state, action, old, successor))
            explore(successor, next_sleep)
            path.pop()
            if reduced:
                local.add(action)

    try:
        explore(initial, frozenset())
    except AssertionError as error:
        witness = " ".join(f"{actor_names[cpu]}:{op}" for cpu, op in path)
        raise AssertionError(f"{error}; schedule {witness}") from None
    return outcomes, steps, len(visited)


@dataclass(frozen=True, slots=True)
class IoState:
    file_pc: tuple = (0, 0)
    lock: int = -1
    cursor: int = 0
    seen: tuple = (-1, -1)
    result: tuple = (-1, -1)
    irq: int = 0
    route: int = 0


def io_moves(s, mutant):
    moves = [(cpu, pc) for cpu, pc in enumerate(s.file_pc)
             if pc != 3 and (pc != 0 or s.lock == -1 or mutant == "unlocked cursor")]
    if s.irq == 0 and s.route == 0:
        moves.append((2, 0))
    if s.irq == 1:
        moves.append((2, 1))
    if s.route == 0 or (s.route == 1 and (s.irq != 1 or mutant == "skip IRQ drain")):
        moves.append((3, s.route))
    return tuple(moves)


def io_step(s, action, mutant):
    cpu, pc = action
    if cpu == 2:
        if pc == 1:
            assert s.route != 2, "IRQ published through released route"
        return replace(s, irq=pc+1)
    if cpu == 3:
        return replace(s, route=pc+1)
    next_pc = put(s.file_pc, cpu, pc+1)
    if pc == 0:
        return replace(s, file_pc=next_pc, seen=put(s.seen, cpu, s.cursor),
                       lock=cpu if mutant != "unlocked cursor" else -1)
    if pc == 1:
        assert s.seen[cpu] == s.cursor, "shared cursor update was lost"
        return replace(s, file_pc=next_pc, cursor=s.cursor+1,
                       result=put(s.result, cpu, s.cursor))
    return replace(s, file_pc=next_pc, lock=-1)


def io_terminal(s):
    assert s.file_pc == (3, 3) and s.cursor == 2 and s.lock == -1, "descriptor leak"
    assert s.route == 2 and s.irq != 1, "IRQ teardown left an acknowledgement in progress"


def check_io():
    model = dict(initial=IoState(), enabled_fn=io_moves, step_fn=io_step,
                 terminal_fn=io_terminal, actor_names=("writer0", "writer1", "irq", "teardown"))
    full, _, _ = check(False, **model)
    reduced, _, _ = check(True, **model)
    assert reduced == full == {(0, 1), (1, 0)}
    for mutant, diagnostic in (("unlocked cursor", "shared cursor"), ("skip IRQ drain", "released route")):
        try:
            check(True, mutant, **model)
        except AssertionError as error:
            assert diagnostic in str(error), error
        else:
            raise AssertionError(f"Undetected mutation: {mutant}")
    print("PASS: descriptor cursor serialization and IRQ teardown match exhaustive outcomes.")


def main():
    reference, full_steps, full_states = check(False)
    reduced, reduced_steps, reduced_states = check(True)
    assert reference == reduced and reference, "reduction changed reachable terminal outcomes"
    assert reduced_steps < full_steps, (reduced_steps, full_steps)
    for bug, diagnostic in [("lose wake", "deadlock"), ("ignore grace period", "RCU reclaimed"),
                            ("reuse allocated page", "duplicate allocation")]:
        try:
            check(True, bug)
        except AssertionError as error:
            assert diagnostic in str(error), error
            print(f"PASS: rejected {bug}: {error}")
        else:
            raise AssertionError(f"Undetected mutation: {bug}")
    print(f"PASS: {len(reduced)} terminal RCU outcomes agree across the DPOR and exhaustive runs.")
    print(f"Explored transitions {reduced_steps}/{full_steps}, stored states {reduced_states}/{full_states}.")
    check_io()


if __name__ == "__main__":
    main()
