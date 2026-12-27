-- Loaded after Slot.lean, without changing ADR5.step or its examples.
open ADR5 Lean in
#eval show IO Unit from do
  let mut frontier : List State := [{}]
  let mut seen := frontier
  for _ in List.range 6 do
    let mut fresh := []
    for s in frontier do
      let f : Frame := ⟨s.latest, s.epoch⟩
      let a := s.slot.getD ⟨f, 0⟩
      let mut edges := []
      for e in [Event.request, .invalidate, .begin f, .cancel s.latest, .cancel a.frame.ticket,
                .timeout a, .complete a .accepted, .complete a .busy, .complete a .failed] do
        let (after, reply) := step s e
        edges := (reply, after) :: edges
        if !seen.contains after then
          fresh := after :: fresh
          seen := after :: seen
      IO.println (Json.mkObj [("before", toJson s), ("edges", toJson edges.reverse)]).compress
    frontier := fresh
