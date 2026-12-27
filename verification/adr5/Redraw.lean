import Lean.Data.Json

/-!
  Finite observable specification of FrameCommit, upstream of the ADR5
  submission slot. begin here starts an offscreen draw, not a Present call.
-/
namespace Redraw
open Lean
inductive Phase where
  | idle | due | drawing | changed
  deriving Repr, DecidableEq, ToJson
inductive Event where
  | request | invalidate | revoke | begin | accepted | busy | occluded | failed
  deriving Repr, DecidableEq, ToJson
open Phase Event

def active (s : Phase) := s == drawing || s == changed
def needed (s : Phase) := s != idle

/-- 'true' is the return value of complete(Accepted). -/
def step (s : Phase) : Event → Phase × Bool
  | request => (if active s then changed else due, false)
  | revoke => (idle, false)
  | invalidate => (due, false)
  | begin => (drawing, false)
  | accepted => (if s = drawing then idle else if s = changed then due else s, active s)
  | busy | occluded | failed => (if active s then due else s, false)

def run (s : Phase) : List Event → Phase
  | [] => s
  | e :: es => run (step s e).1 es

theorem accepted_iff (s : Phase) (e : Event) :
    (step s e).2 = true ↔ active s = true ∧ e = accepted := by
  cases s <;> cases e <;> decide

theorem revoke_sticky (s : Phase) (es : List Event)
    (revoked : active s = false) (noStart : ∀ e ∈ es, e ≠ begin) :
    active (run s es) = false := by
  induction es generalizing s with
  | nil => exact revoked
  | cons e _ ih =>
    apply ih (step s e).1 _ (fun z h => noStart z (List.mem_cons_of_mem e h))
    have h := noStart e (by simp)
    cases s <;> cases e <;> first | contradiction | decide

theorem keep_redraw (s : Phase) (es : List Event)
    (waiting : s = due ∨ s = changed)
    (noReset : ∀ e ∈ es, e ≠ begin ∧ e ≠ revoke) :
    run s es = due ∨ run s es = changed := by
  induction es generalizing s with
  | nil => exact waiting
  | cons e _ ih =>
    apply ih (step s e).1 _ (fun z h => noReset z (List.mem_cons_of_mem e h))
    rcases noReset e (by simp) with ⟨a, b⟩
    rcases waiting with rfl | rfl <;> cases e <;> first | contradiction | decide

theorem retry_after_rejection (s : Phase) (e : Event) (started : active s = true)
    (reject : e = busy ∨ e = occluded ∨ e = failed) :
    step s e = (due, false) := by
  rcases reject with rfl | rfl | rfl <;> simp [step, started]

/-- Counterexample to clearing the pending flag on every successful completion. -/
def naiveComplete (s : Phase) := if active s then idle else s
theorem wake_lost :
    naiveComplete (run due [begin, request]) = idle ∧
    run due [begin, request, accepted] = due := by decide

/-- This interface cannot identify completions. A second begin before draining
    the old reply allows the old reply to masquerade as success of a new draw. -/
theorem overlap_is_outside_contract :
    (step (run due [begin, revoke, begin]) accepted).2 = true ∧
    (step (run due [begin, revoke]) accepted).2 = false := by decide

def rows : IO Unit := do
  for s in [idle, due, drawing, changed] do
    for e in [request, invalidate, revoke, begin, accepted, busy, occluded, failed] do
      let (next, committed) := step s e
      IO.println (Json.mkObj [("phase", toJson s), ("event", toJson e),
        ("accepted", toJson committed), ("canSubmit", toJson (active next)),
        ("needed", toJson (needed next)),
        ("neededAfterAccept", toJson (needed (step next accepted).1))]).compress
end Redraw

def main : IO Unit := Redraw.rows
