import Lean.Data.Json

/- One retained profile entry. A missing floor is exhausted. Positive revisions
   identify loaded or issued tokens, with zero standing for no token. -/
namespace ProfileRevision
open Lean

def limit : Nat := 18446744073709551615

def invalidate (floor : Option Nat) (loaded issued : Nat) : Option Nat :=
  floor.bind fun f =>
    let last := max loaded issued
    if last < limit then some (max f (last + 1)) else none

-- This is only the revision guard. Passing it does not authorize a write.
def admits (floor : Option Nat) (token : Nat) : Prop :=
  ∃ f, floor = some f ∧ f ≤ token

theorem survives_iff (floor : Option Nat) (loaded issued token : Nat) (bound : token ≤ limit) :
    admits (invalidate floor loaded issued) token ↔
      admits floor token ∧ loaded < token ∧ issued < token := by
  by_cases h : max loaded issued < limit <;> cases floor <;> simp [invalidate, admits, h] <;> omega

def run (floor : Option Nat) : List (Nat × Nat) → Option Nat
  | [] => floor
  | (loaded, issued) :: tail => run (invalidate floor loaded issued) tail

theorem retired_forever (floor : Option Nat) (loaded issued token : Nat) (bound : token ≤ limit)
    (old : token ≤ loaded ∨ token ≤ issued) (tail : List (Nat × Nat)) :
    ¬ admits (run (invalidate floor loaded issued) tail) token := by
  suffices ∀ f, ¬ admits f token → ¬ admits (run f tail) token by
    apply this
    rw [survives_iff _ _ _ _ bound]
    omega
  induction tail with
  | nil => exact fun _ h => h
  | cons e _ ih =>
    intro f h
    apply ih
    rw [survives_iff _ _ _ _ bound]
    exact fun allowed => h allowed.1

theorem exhausted_stays_closed (tail : List (Nat × Nat)) : run none tail = none := by
  induction tail with
  | nil => rfl
  | cons _ _ ih => exact ih

theorem no_wrap (floor : Option Nat) (loaded issued : Nat)
    (last : loaded = limit ∨ issued = limit) (tail : List (Nat × Nat)) :
    run (invalidate floor loaded issued) tail = none := by
  have h : ¬ max loaded issued < limit := by omega
  simpa [invalidate, h] using exhausted_stays_closed tail

theorem last_token_available : invalidate (some 1) 0 (limit - 1) = some limit := by decide

def rows : IO Unit := do
  let values := [0, 1, 2, 40, 41, limit - 1, limit]
  for n in values do
    let floor := if n = 0 then none else some n
    for loaded in values do
      IO.println (Json.mkObj [("floor", toJson floor), ("loaded", toJson loaded),
        ("cases", toJson (values.map fun i => (i, invalidate floor loaded i)))]).compress
end ProfileRevision

def main : IO Unit := ProfileRevision.rows
