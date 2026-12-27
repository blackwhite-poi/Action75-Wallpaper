import Lean.Data.Json

/- One serialized session, after deduplication. An accept is a caller's
   decision to commit an attempt. The model never calls a driver. -/
namespace Selection
open Lean

def limit : Nat := 18446744073709551615

structure State where
  latest : Nat := 0
  active : Nat := 0
  pending : Bool := false
  deriving DecidableEq

inductive Event where
  | issue
  | accept (id : Nat)
  | reject (id : Nat)
  | clear

-- The second component is the public return value, with true encoded as 1.
def step (s : State) : Event → State × Nat
  | .issue =>
    if s.latest < limit then
      ({s with latest := s.latest + 1, pending := true}, s.latest + 1)
    else (s, 0)
  | .accept id =>
    if s.pending = true ∧ id = s.latest then
      ({s with active := id, pending := false}, 1)
    else (s, 0)
  | .reject id => (if id = s.latest then {s with pending := false} else s, 0)
  | .clear => ({s with active := 0, pending := false}, 0)

def run (s : State) : List Event → State
  | [] => s
  | e :: es => run (step s e).1 es

def WF (s : State) : Prop :=
  s.latest ≤ limit ∧ s.active ≤ s.latest ∧ (s.pending = true → s.active < s.latest)

def Retired (s : State) (id : Nat) : Prop :=
  0 < id ∧ id ≤ s.latest ∧ id ≠ s.active ∧ (s.pending = true → id < s.latest)

theorem wf_step (s : State) (e : Event) (h : WF s) : WF (step s e).1 := by
  cases e <;> simp only [step]
  all_goals repeat' split
  all_goals simp_all [WF] <;> omega

theorem wf_run (es : List Event) : WF (run {} es) := by
  suffices ∀ s : State, WF s → WF (run s es) from this {} (by simp [WF])
  induction es with
  | nil => exact fun _ h => h
  | cons e _ ih => exact fun s h => ih _ (wf_step s e h)

theorem failed_preserves_active (s : State) (id : Nat) :
    (step s (.reject id)).1.active = s.active := by
  simp only [step]; split <;> rfl

theorem issue_preserves_active (s : State) :
    (step s .issue).1.active = s.active := by
  simp only [step]; split <;> rfl

theorem late_accept_ignored (s : State) (id : Nat)
    (late : s.pending = false ∨ id ≠ s.latest) :
    step s (.accept id) = (s, 0) := by
  rcases late with h | h <;> simp [step, h]

theorem accepted_once (s : State) (id : Nat) (ok : (step s (.accept id)).2 = 1) :
    (step s (.accept id)).1.active = id ∧ (step s (.accept id)).1.pending = false := by
  simp only [step] at *
  split <;> simp_all

theorem retired_step (s : State) (e : Event) (id : Nat) (h : Retired s id) :
    Retired (step s e).1 id := by
  cases e <;> simp only [step]
  all_goals repeat' split
  all_goals simp_all [Retired] <;> omega

theorem never_revives (s : State) (id : Nat) (es : List Event) (h : Retired s id) :
    id ≠ (run s es).active := by
  induction es generalizing s with
  | nil => exact h.2.2.1
  | cons e _ ih => exact ih _ (retired_step s e id h)

theorem replaced_stays_inactive (s : State) (id : Nat) (es : List Event)
    (wf : WF s) (live : 0 < s.active) (ok : (step s (.accept id)).2 = 1) :
    s.active ≠ (run (step s (.accept id)).1 es).active := by
  apply never_revives
  simp only [step] at *
  split <;> simp_all [Retired, WF] <;> omega

theorem cleared_stays_inactive (s : State) (id : Nat) (es : List Event)
    (issued : 0 < id ∧ id ≤ s.latest) :
    id ≠ (run (step s .clear).1 es).active := by
  apply never_revives
  simp [step, Retired] <;> omega

theorem rejected_stays_inactive (s : State) (es : List Event)
    (wf : WF s) (pending : s.pending = true) :
    s.latest ≠ (run (step s (.reject s.latest)).1 es).active := by
  apply never_revives
  simp_all [step, Retired, WF] <;> omega

theorem zero_never_accepted (s : State) (wf : WF s) : step s (.accept 0) = (s, 0) := by
  apply late_accept_ignored
  cases p : s.pending <;> simp_all [WF] <;> omega

theorem exhausted (s : State) (h : s.latest = limit) : step s .issue = (s, 0) := by
  simp [step, h]

theorem failed_replacement_witness :
    let s := run {} [.issue, .accept 1, .issue, .reject 2]
    s.active = 1 ∧ s.latest = 2 ∧ step s (.accept 2) = (s, 0) := by decide

-- Before the sixth operation no sequence can have issued more than five IDs.
def events (n : Nat) : List (String × Event) :=
  [("B", .issue), ("A", .accept n), ("R", .reject n), ("a", .accept (n - 1)),
   ("r", .reject (n - 1)), ("C", .clear), ("Z", .accept 0), ("F", .accept (n + 1))]

def key (s : State) := [s.latest, s.active, s.pending.toNat]

def rows : IO Unit := do
  for n in List.range 6 do
    for active in List.range (n + 1) do
      for pending in [false, true] do
        let s : State := ⟨n, active, pending⟩
        if !pending || active < n then
          let transitions := (events n).map fun op =>
            let (next, reply) := step s op.2
            (op.1, toJson (key next ++ [reply]))
          IO.println (Json.mkObj (("state", toJson (key s)) :: transitions)).compress
end Selection

def main : IO Unit := Selection.rows
