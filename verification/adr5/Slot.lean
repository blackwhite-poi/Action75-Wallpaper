import Lean.Data.Json

/-!
  ADR-0005 | A single session's selection-commit slot. Lean 4.8, no mathlib.
  The only visible submission effect is 'send'. A dispatch number distinguishes
  repeated Busy attempts on one ticket. The reducer never calls a driver.
-/
namespace ADR5
open Lean

abbrev Ticket := Nat

structure Frame where
  ticket : Ticket
  epoch : Nat
  deriving Repr, DecidableEq, ToJson

structure Attempt where
  frame : Frame
  serial : Nat
  deriving Repr, DecidableEq, ToJson

inductive Outcome where
  | accepted | busy | failed
  deriving Repr, DecidableEq, ToJson

inductive Event where
  | request
  | invalidate
  | cancel (ticket : Ticket)
  | begin (frame : Frame)
  | timeout (attempt : Attempt)
  | complete (attempt : Attempt) (outcome : Outcome)
  deriving Repr, DecidableEq, ToJson

inductive Reply where
  | issued (frame : Frame)
  | cancelled (ticket : Ticket)
  | settling
  | invalidated
  | ignored
  | send (attempt : Attempt)
  | unknown
  | retryable
  | settled (attempt : Attempt) (outcome : Outcome)
  deriving Repr, DecidableEq, ToJson

structure State where
  latest : Ticket := 0
  pending : Bool := false
  epoch : Nat := 0
  serial : Nat := 0
  slot : Option Attempt := none
  uncertain : Bool := false
  stopRetry : Bool := false
  last : Option Attempt := none
  deriving Repr, DecidableEq, ToJson

def owner (s : State) := s.slot.map (fun a => a.frame.ticket)

/-- Epoch stands for a revision of all validated ownership facts combined.
    A change to any bound fact is an invalidate, even a reconnect to the same screen. -/
def eligible (s : State) (f : Frame) : Prop :=
  s.slot = none ∧ s.pending = true ∧ f.ticket = s.latest ∧ f.epoch = s.epoch

instance (s : State) (f : Frame) : Decidable (eligible s f) := by
  unfold eligible
  infer_instance

def retryOK (s : State) (a : Attempt) (r : Outcome) : Bool :=
  r == .busy && a.frame.ticket == s.latest && a.frame.epoch == s.epoch &&
    !s.stopRetry && !s.uncertain

/-- Settlement, including the last confirmed snapshot and release, is one state change.
    The result of a previous epoch is a historical receipt only. -/
def settle (s : State) (a : Attempt) (r : Outcome) : State × Reply :=
  let again := retryOK s a r
  let update := r == .accepted && a.frame.epoch == s.epoch
  let newState := { s with
    slot := none, uncertain := false, stopRetry := false
    pending := if a.frame.ticket = s.latest then again else s.pending
    last := if update then some a else s.last }
  (newState, if again then .retryable else .settled a r)

def step (s : State) : Event → State × Reply
  | .request =>
      ({s with latest := s.latest + 1, pending := true},
       .issued ⟨s.latest + 1, s.epoch⟩)
  | .invalidate =>
      ({s with epoch := s.epoch + 1, pending := false},
       if s.slot = none then .invalidated else .settling)
  | .cancel t =>
      if owner s = some t then ({s with stopRetry := true}, .settling)
      else if t = s.latest ∧ s.pending then ({s with pending := false}, .cancelled t)
      else (s, .ignored)
  | .begin f =>
      if eligible s f then
        let a : Attempt := ⟨f, s.serial + 1⟩
        ({s with pending := false, serial := a.serial, slot := some a,
                 uncertain := false, stopRetry := false}, .send a)
      else (s, .ignored)
  | .timeout a =>
      if s.slot = some a then ({s with uncertain := true}, .unknown)
      else (s, .ignored)
  | .complete a r =>
      if s.slot = some a then settle s a r else (s, .ignored)

def run (s : State) : List Event → State
  | [] => s
  | e :: es => run (step s e).1 es

/- Spoofed policies and concrete falsifiers. A report that checks only
   "no bad submissions" would also let a player which never draws pass. -/
namespace Negative
def first : Frame := ⟨1, 0⟩
def second : Frame := ⟨2, 0⟩
def b : Attempt := ⟨first, 1⟩
def start : State := run {} [.request, .begin first]
def queued : State := (step start .request).1
def uncertain : State := (step queued (.timeout b)).1

/-- A rule using only "some request is pending" accepts a stale same-pack result. -/
def samePack (s : State) (_ : Frame) : Bool := s.pending && s.slot.isNone
theorem same_pack_counterexample :
    let s := run {} [.request, .request]
    samePack s first = true ∧ (step s (.begin first)).2 = .ignored ∧
    (step s (.begin second)).2 = .send ⟨second, 1⟩ := by decide

/-- Clearing the slot at the deadline would let a second attempt overlap. -/
def freeAtTimeout (s : State) := {s with slot := none}
theorem timeout_counterexample :
    (step (freeAtTimeout uncertain) (.begin second)).2 = .send ⟨second, 2⟩ ∧
    (step uncertain (.begin second)).2 = .ignored ∧
    uncertain.slot = some b ∧ uncertain.last = none := by decide

/-- Comparing only ticket identity admits a late completion of an earlier Busy attempt. -/
def ticketOnly (s : State) (a : Attempt) : Bool := owner s == some a.frame.ticket
theorem stale_completion_counterexample :
    let s := run start [.complete b .busy, .begin first]
    ticketOnly s b = true ∧ (step s (.complete b .accepted)).2 = .ignored ∧
    s.slot = some ⟨first, 2⟩ ∧ s.last = none := by decide

/-- A policy which returns success on cancel before settlement lies about the slot. -/
def acknowledgeImmediately (_ : State) (t : Ticket) : Reply := .cancelled t
theorem premature_cancel_counterexample :
    acknowledgeImmediately start 1 = .cancelled 1 ∧
    (step start (.cancel 1)).2 = .settling ∧
    (run start [.cancel 1, .complete b .accepted]).last = some b := by decide
end Negative

/- Universal safety results on the executable reducer. -/
theorem send_iff (s : State) (e : Event) (a : Attempt) :
    (step s e).2 = .send a ↔
    e = .begin a.frame ∧ eligible s a.frame ∧ a.serial = s.serial + 1 := by
  cases a with
  | mk f n =>
    cases e <;> simp [step, settle]
    all_goals repeat' split
    all_goals simp_all
    all_goals intro eq; subst f; simp_all [eq_comm]

theorem can_begin (s : State) (f : Frame) (ok : eligible s f) :
    (step s (.begin f)).2 = .send ⟨f, s.serial + 1⟩ ∧
    (step s (.begin f)).1.slot = some ⟨f, s.serial + 1⟩ := by
  simp [step, ok]

theorem stale_complete (s : State) (a : Attempt) (r : Outcome)
    (other : s.slot ≠ some a) : step s (.complete a r) = (s, .ignored) := by
  simp [step, other]

theorem winner_settling (s : State) (a : Attempt) (h : s.slot = some a) :
    (step s (.cancel a.frame.ticket)).2 = .settling ∧
    (step s .invalidate).2 = .settling := by
  simp [step, owner, h]

theorem timeout_pins (s : State) (a : Attempt) (h : s.slot = some a) :
    step s (.timeout a) = ({s with uncertain := true}, .unknown) := by
  simp [step, h]

/-- No successful pre-slot cancellation can later own a slot. This predicate
    is phrased solely in terms of state, not an extra terminal log. -/
def Retired (s : State) (t : Ticket) : Prop :=
  t ≤ s.latest ∧ (t = s.latest → s.pending = false) ∧ owner s ≠ some t

def WF (s : State) : Prop :=
  ∀ a, s.slot = some a → a.frame.ticket ≤ s.latest ∧ a.serial = s.serial

theorem wf_step (s : State) (e : Event) (h : WF s) : WF (step s e).1 := by
  intro a
  cases e <;> simp only [step, settle]
  all_goals repeat' split
  all_goals simp_all [WF, eligible]
  case request =>
    intro hslot
    exact Nat.le.step (h _ hslot).1
  all_goals intro eq; subst a; simp_all

theorem retired_step (s : State) (e : Event) (t : Ticket) (h : Retired s t) :
    Retired (step s e).1 t := by
  rcases h with ⟨le, off, gone⟩
  cases e <;> simp only [step, settle]
  all_goals repeat' split
  all_goals simp_all [Retired, owner, eligible]
  case request => exact ⟨Nat.le.step le, Nat.ne_of_lt (Nat.lt_succ_of_le le)⟩
  all_goals apply Ne.symm; assumption

theorem retired_run (s : State) (es : List Event) (t : Ticket) (h : Retired s t) :
    Retired (run s es) t := by
  induction es generalizing s with
  | nil => exact h
  | cons e _ ih => exact ih _ (retired_step s e t h)

theorem no_resend (s : State) (es : List Event) (e : Event) (a : Attempt)
    (retired : Retired s a.frame.ticket) : (step (run s es) e).2 ≠ .send a := by
  intro sent
  have valid := ((send_iff _ _ _).mp sent).2.1
  have off := (retired_run s es _ retired).2.1 valid.2.2.1
  exact Bool.noConfusion (off.symm.trans valid.2.1)

theorem cancel_retires (s : State) (t : Ticket)
    (h : (step s (.cancel t)).2 = .cancelled t) :
    Retired (step s (.cancel t)).1 t := by
  simp only [step] at h ⊢
  by_cases held : owner s = some t
  · simp [held] at h
  by_cases active : t = s.latest ∧ s.pending = true
  · rw [if_neg held, if_pos active]
    exact ⟨Nat.le_of_eq active.1, fun _ => rfl, held⟩
  · simp [held, active] at h

theorem wf_run (es : List Event) : WF (run {} es) := by
  suffices ∀ (s : State), WF s → WF (run s es) from this {} (by simp [WF])
  induction es with
  | nil => exact fun _ h => h
  | cons e _ ih => exact fun s h => ih _ (wf_step s e h)

/-- No pending request ever reuses a ticket. No future send reuses a dispatch serial. -/
theorem monotone_step (s : State) (e : Event) :
    s.latest ≤ (step s e).1.latest ∧ s.serial ≤ (step s e).1.serial ∧
    s.epoch ≤ (step s e).1.epoch := by
  cases e <;> simp only [step, settle]
  all_goals repeat' split
  all_goals simp [Nat.le_succ]

theorem monotone_run (s : State) (es : List Event) :
    s.latest ≤ (run s es).latest ∧ s.serial ≤ (run s es).serial ∧
    s.epoch ≤ (run s es).epoch := by
  induction es generalizing s with
  | nil => simp [run]
  | cons e _ ih =>
    have i := ih (step s e).1
    have j := monotone_step s e
    exact ⟨Nat.le_trans j.1 i.1, Nat.le_trans j.2.1 i.2.1, Nat.le_trans j.2.2 i.2.2⟩

theorem new_request_fresh (s : State) (es : List Event) :
    s.latest < (step (run s es) .request).1.latest := by
  exact Nat.lt_succ_of_le (monotone_run s es).1

theorem serial_fresh (s : State) (es : List Event) (e : Event) (a : Attempt)
    (h : (step (run s es) e).2 = .send a) : s.serial < a.serial := by
  rw [((send_iff _ _ _).mp h).2.2]
  exact Nat.lt_succ_of_le (monotone_run s es).2.1

theorem no_old_epoch (s : State) (es : List Event) (e : Event) (a : Attempt)
    (h : (step (run (step s .invalidate).1 es) e).2 = .send a) :
    s.epoch < a.frame.epoch := by
  rw [((send_iff _ _ _).mp h).2.1.2.2.2]
  exact (monotone_run (step s .invalidate).1 es).2.2

theorem settled_retires (s : State) (a : Attempt) (r : Outcome)
    (wf : WF s) (h : (step s (.complete a r)).2 = .settled a r) :
    Retired (step s (.complete a r)).1 a.frame.ticket := by
  by_cases held : s.slot = some a
  · have le := (wf _ held).1
    simp [step, held, settle] at h
    simp [step, held, settle, Retired, owner, le, h]
    exact fun eq ne => False.elim (ne eq)
  · simp [step, held] at h

theorem retired_no_second_terminal (s : State) (t : Ticket) (es : List Event)
    (gone : Retired s t) (a : Attempt) (r : Outcome) (id : a.frame.ticket = t) :
    (step (run s es) (.complete a r)).2 = .ignored ∧
    (step (run s es) (.cancel t)).2 = .ignored := by
  have dead := retired_run s es t gone
  have notHeld : (run s es).slot ≠ some a := by
    intro h
    apply dead.2.2
    simp [owner, h, id]
  have notActive : ¬(t = (run s es).latest ∧ (run s es).pending = true) := by
    intro h
    exact Bool.noConfusion ((dead.2.1 h.1).symm.trans h.2)
  simp [step, notHeld, dead.2.2, notActive]

def unmatched (a : Attempt) (e : Event) : Prop := ∀ r, e ≠ .complete a r

theorem pinned_step (s : State) (a : Attempt) (e : Event)
    (held : s.slot = some a) (other : unmatched a e) :
    (step s e).1.slot = some a ∧ (step s e).1.last = s.last ∧
    (s.uncertain = true → (step s e).1.uncertain = true) ∧
    (s.stopRetry = true → (step s e).1.stopRetry = true) := by
  cases e <;> simp [step, eligible, held]
  all_goals repeat' split
  all_goals simp_all [unmatched]

theorem pinned_run (s : State) (a : Attempt) (es : List Event)
    (held : s.slot = some a) (other : ∀ e ∈ es, unmatched a e) :
    (run s es).slot = some a ∧ (run s es).last = s.last ∧
    (s.uncertain = true → (run s es).uncertain = true) ∧
    (s.stopRetry = true → (run s es).stopRetry = true) := by
  induction es generalizing s with
  | nil => simp [run, held]
  | cons e tail ih =>
    have h := pinned_step s a e held (other e (by simp))
    have i := ih _ h.1 (fun z mem => other z (List.mem_cons_of_mem e mem))
    exact ⟨i.1, i.2.1.trans h.2.1, fun u => i.2.2.1 (h.2.2.1 u),
           fun c => i.2.2.2 (h.2.2.2 c)⟩

theorem no_overlap (s : State) (a : Attempt) (es : List Event) (e : Event)
    (held : s.slot = some a) (other : ∀ z ∈ es, unmatched a z) (b : Attempt) :
    (step (run s es) e).2 ≠ .send b := by
  intro h
  have p := (pinned_run s a es held other).1
  have empty := ((send_iff _ _ _).mp h).2.1.1
  exact Option.noConfusion (empty.symm.trans p)

theorem accepted_records (s : State) (a : Attempt)
    (held : s.slot = some a) (fresh : a.frame.epoch = s.epoch) :
    let next := step s (.complete a .accepted)
    next.1.last = some a ∧ next.1.slot = none ∧ next.2 = .settled a .accepted := by
  simp [step, settle, held, fresh, retryOK]

theorem record_requires_acceptance (s : State) (e : Event)
    (changed : (step s e).1.last ≠ s.last) :
    ∃ a, e = .complete a .accepted ∧ s.slot = some a ∧
      a.frame.epoch = s.epoch ∧ (step s e).1.last = some a := by
  cases e <;> simp [step, settle] at changed ⊢
  all_goals repeat' split at changed
  all_goals simp_all

theorem busy_never_submits (s : State) (a : Attempt) :
    (step s (.complete a .busy)).1.last = s.last := by
  by_cases h : s.slot = some a <;> simp [step, settle, h]

theorem retriable_exactly_when (s : State) (a : Attempt) (r : Outcome)
    (held : s.slot = some a) :
    (step s (.complete a r)).2 = .retryable ↔
      r = .busy ∧ a.frame.ticket = s.latest ∧ a.frame.epoch = s.epoch ∧
      s.stopRetry = false ∧ s.uncertain = false := by
  simp [step, held, settle, retryOK, and_assoc]

theorem unknown_no_retry (s : State) (a : Attempt) (es : List Event)
    (held : s.slot = some a) (other : ∀ z ∈ es, unmatched a z) :
    let waiting := run (step s (.timeout a)).1 es
    waiting.slot = some a ∧ waiting.uncertain = true ∧ waiting.last = s.last ∧
      (step waiting (.complete a .busy)).2 = .settled a .busy := by
  rw [timeout_pins s a held]
  let timed := {s with uncertain := true}
  have p := pinned_run timed a es held other
  have u := p.2.2.1 rfl
  exact ⟨p.1, u, p.2.1, by simp [step, settle, retryOK, show _ = _ from p.1, u, timed]⟩

/-- Supersession while still preparing retires the previous ticket, even
    for identical wallpaper contents. A current slot owner is excluded. -/
theorem superseded_retires (s : State) (t : Ticket)
    (issued : t ≤ s.latest) (beforeSlot : owner s ≠ some t) :
    Retired (step s .request).1 t := by
  exact ⟨Nat.le.step issued, fun h => False.elim (Nat.ne_of_lt (Nat.lt_succ_of_le issued) h),
         beforeSlot⟩

theorem rejected_late_completion (s : State) (a : Attempt) (r : Outcome)
    (old : a.frame.epoch ≠ s.epoch) :
    (step s (.complete a r)).1.last = s.last := by
  by_cases h : s.slot = some a <;> simp [step, settle, h, old]

theorem cancel_in_flight_no_retry (s : State) (a : Attempt) (es : List Event)
    (held : s.slot = some a) (other : ∀ z ∈ es, unmatched a z) :
    let after := run (step s (.cancel a.frame.ticket)).1 es
    (step after (.complete a .busy)).2 = .settled a .busy := by
  have h : (step s (.cancel a.frame.ticket)).1 = { s with stopRetry := true } := by
    simp [step, owner, held]
  rw [h]
  have p := pinned_run {s with stopRetry := true} a es held other
  simp [step, settle, retryOK, p.1, p.2.2.2 rfl]

theorem old_attempt_stays_out (s : State) (es : List Event) (a : Attempt)
    (released : s.slot ≠ some a) (seen : a.serial ≤ s.serial) :
    (run s es).slot ≠ some a := by
  induction es generalizing s with
  | nil => exact released
  | cons e _ ih =>
    apply ih (step s e).1 _ (Nat.le_trans seen (monotone_step s e).2.1)
    cases e <;> simp only [step, settle]
    all_goals repeat' split
    all_goals simp [released]
    intro eq
    have heq := congrArg Attempt.serial eq
    exact Nat.ne_of_lt (Nat.lt_succ_of_le seen) heq.symm

/-- A Busy result may invite a new *attempt*. The preceding attempt can
    no longer resolve it, even when frame and ticket are unchanged. -/
theorem no_duplicate_resolution (s : State) (a : Attempt) (r r' : Outcome)
    (es : List Event) (wf : WF s) (held : s.slot = some a) :
    let after := run (step s (.complete a r)).1 es
    step after (.complete a r') = (after, .ignored) := by
  apply stale_complete
  apply old_attempt_stays_out
  · simp [step, held, settle]
  · simp [step, held, settle, (wf _ held).2]

theorem queue_progress (s : State) (a : Attempt) (r : Outcome)
    (wf : WF s) (held : s.slot = some a) :
    let queued := (step s .request).1
    let freed := (step queued (.complete a r)).1
    let fresh : Frame := ⟨s.latest + 1, s.epoch⟩
    (step freed (.begin fresh)).2 = .send ⟨fresh, s.serial + 1⟩ := by
  have ne := Nat.ne_of_lt (Nat.lt_succ_of_le (wf a held).1)
  simp [step, settle, held, ne, eligible]

/-- Portable trace fixtures for comparing one event and its public effects at a time. -/
def examples : List (String × List Event) :=
  let a := Negative.b
  let b := Negative.first
  let c := Negative.second
  let next : Attempt := ⟨c, 2⟩
  let retry : Attempt := ⟨b, 2⟩
  [ ("superseded", [.request, .request, .begin b, .begin c, .complete ⟨c, 1⟩ .accepted])
  , ("withdraw_first", [.request, .cancel 1, .begin b, .complete a .accepted])
  , ("slot_first", [.request, .begin b, .request, .cancel 1, .begin c,
      .complete a .accepted, .begin c, .complete next .accepted, .complete a .accepted])
  , ("timeout_pending", [.request, .begin b, .timeout a, .request, .begin c, .begin b,
      .complete next .accepted, .complete a .accepted, .begin c, .complete next .failed])
  , ("timeout_busy", [.request, .begin b, .timeout a, .complete a .busy, .begin b])
  , ("busy_revalidated", [.request, .begin b, .complete a .busy, .begin b,
      .complete a .accepted, .complete retry .accepted, .begin b])
  , ("cancel_busy", [.request, .begin b, .cancel 1, .complete a .busy, .begin b])
  , ("old_epoch", [.request, .begin b, .invalidate, .request, .begin c, .complete a .accepted,
      .begin c, .begin ⟨2, 1⟩, .complete ⟨⟨2, 1⟩, 2⟩ .accepted])
  , ("failed_keeps_last", [.request, .begin b, .complete a .accepted, .request, .begin c,
      .complete next .failed, .begin c]) ]

def emit (name : String) (events : List Event) : IO Unit := do
  let mut s : State := {}
  let mut index := 0
  for e in events do
    let (after, reply) := step s e
    IO.println (Json.mkObj [("case", toJson name), ("index", toJson index), ("event", toJson e),
      ("reply", toJson reply), ("after", toJson after)]).compress
    index := index + 1
    s := after

end ADR5

def main : IO Unit := do
  for (name, events) in ADR5.examples do
    ADR5.emit name events
