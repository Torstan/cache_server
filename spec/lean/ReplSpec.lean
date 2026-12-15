/-
  CacheSpec/Repl.lean — Implementation-independent formal contract and
  multi-step reachability/convergence proofs for `cache_server` master-replica
  replication (`CACHE.REPL` protocol v2).

  Depends ONLY on the external observable contract:
    - Master per-slot published sequence and historical slot states
    - Wire frames: BEGIN(reset), SNAPSHOT(slot, base_seq, state), LOG(slot, seq, state), DONE(targets)
    - Replica observable slot status (offline / catchingUp / online) & client read contract (TRYAGAIN vs exact prefix)

  Zero coupling to `MasterReplicator`, `SlaveReplicator`, `BinlogBuffer`, or snapshot wire encoding.
-/

namespace CacheSpec.Repl

inductive SyncStatus where
  | offline
  | catchingUp
  | online
  deriving Repr, DecidableEq

structure ReplicaSlot (Val : Type) where
  status       : SyncStatus
  appliedSeq   : Nat
  needSnapshot : Bool
  val          : Val
  deriving Repr, DecidableEq

structure MasterHistory (Val : Type) where
  publishedSeq : Nat → Nat
  stateAt      : Nat → Nat → Val

structure ReplicaView (Val : Type) where
  sessionId : Option String
  slots     : Nat → ReplicaSlot Val

structure SystemState (Val : Type) where
  emptyVal : Val
  master   : MasterHistory Val
  replica  : ReplicaView Val

/-- Initial empty system state: every slot at seq 0 with `emptyVal`, replica offline with no session. -/
def initState {Val : Type} (emptyVal : Val) : SystemState Val :=
  { emptyVal := emptyVal
    master := { publishedSeq := fun _ => 0, stateAt := fun _ _ => emptyVal }
    replica :=
      { sessionId := none
        slots := fun _ =>
          { status := .offline, appliedSeq := 0, needSnapshot := false, val := emptyVal } } }

/-- External invariant of the replication contract:
    1. Every slot's `appliedSeq ≤ master.publishedSeq s`.
    2. Every slot's observable value equals `master.stateAt s appliedSeq` (exact prefix fidelity).
    3. Any `online` slot has `needSnapshot = false`. -/
def contractInvariant {Val : Type} (st : SystemState Val) : Prop :=
  (∀ s, st.master.stateAt s 0 = st.emptyVal) ∧
  (∀ s, (st.replica.slots s).appliedSeq ≤ st.master.publishedSeq s) ∧
  (∀ s, (st.replica.slots s).val = st.master.stateAt s (st.replica.slots s).appliedSeq) ∧
  (∀ s, (st.replica.slots s).status = .online → (st.replica.slots s).needSnapshot = false)

/-- External observable transition events. -/
inductive Event (Val : Type) where
  | masterWrite (slot : Nat) (newVal : Val)
  | recvBegin (sid : String) (reset : Bool)
  | recvSnapshot (sid : String) (slot baseSeq : Nat) (snapVal : Val)
  | recvLog (sid : String) (slot seq : Nat) (postVal : Val)
  | recvDone (sid : String) (targets : List (Nat × Nat))
  deriving Repr, DecidableEq

/-- Helper: apply a single `DONE` target list to replica slots. -/
def applyDoneTargets {Val : Type} (targets : List (Nat × Nat))
    (slots : Nat → ReplicaSlot Val) : Nat → ReplicaSlot Val :=
  match targets with
  | [] => slots
  | (s, target) :: rest =>
    let updated := fun id =>
      if id = s then
        let cur := slots s
        if cur.needSnapshot then cur
        else { cur with status := if cur.appliedSeq ≥ target then .online else .catchingUp }
      else
        slots id
    applyDoneTargets rest updated

/-- Exact external step relation (models valid transitions + fault/rejection paths). -/
inductive Step {Val : Type} : SystemState Val → Event Val → SystemState Val → Prop where
  | masterWrite (st : SystemState Val) (s : Nat) (newVal : Val) :
      Step st (.masterWrite s newVal)
        { st with
          master :=
            { publishedSeq := fun id => if id = s then st.master.publishedSeq s + 1 else st.master.publishedSeq id
              stateAt := fun id q =>
                if id = s ∧ q = st.master.publishedSeq s + 1 then newVal else st.master.stateAt id q } }
  | recvBeginReset (st : SystemState Val) (sid : String) (hNe : sid ≠ "") :
      Step st (.recvBegin sid true)
        { st with
          replica :=
            { sessionId := some sid
              slots := fun _ =>
                { status := .offline, appliedSeq := 0, needSnapshot := false, val := st.emptyVal } } }
  | recvBeginContinue (st : SystemState Val) (sid : String)
      (hNe : sid ≠ "") (hMatch : st.replica.sessionId = some sid) :
      Step st (.recvBegin sid false) st
  | recvSnapshotOk (st : SystemState Val) (sid : String) (s baseSeq : Nat) (snapVal : Val)
      (hSess : st.replica.sessionId = some sid)
      (hSeq : baseSeq ≤ st.master.publishedSeq s)
      (hVal : snapVal = st.master.stateAt s baseSeq) :
      Step st (.recvSnapshot sid s baseSeq snapVal)
        { st with
          replica :=
            { st.replica with
              slots := fun id =>
                if id = s then
                  { status := .catchingUp, appliedSeq := baseSeq, needSnapshot := false, val := snapVal }
                else
                  st.replica.slots id } }
  | recvSnapshotInvalid (st : SystemState Val) (sid : String) (s baseSeq : Nat) (snapVal : Val)
      (hSess : st.replica.sessionId = some sid) :
      Step st (.recvSnapshot sid s baseSeq snapVal)
        { st with
          replica :=
            { st.replica with
              slots := fun id =>
                if id = s then
                  { (st.replica.slots s) with status := .offline, needSnapshot := true }
                else
                  st.replica.slots id } }
  | recvLogDuplicate (st : SystemState Val) (sid : String) (s seq : Nat) (postVal : Val)
      (hSess : st.replica.sessionId = some sid)
      (hNoSnap : (st.replica.slots s).needSnapshot = false)
      (hDup : seq ≤ (st.replica.slots s).appliedSeq) :
      Step st (.recvLog sid s seq postVal) st
  | recvLogApply (st : SystemState Val) (sid : String) (s seq : Nat) (postVal : Val)
      (hSess : st.replica.sessionId = some sid)
      (hNoSnap : (st.replica.slots s).needSnapshot = false)
      (hNext : seq = (st.replica.slots s).appliedSeq + 1)
      (hSeq : seq ≤ st.master.publishedSeq s)
      (hVal : postVal = st.master.stateAt s seq) :
      Step st (.recvLog sid s seq postVal)
        { st with
          replica :=
            { st.replica with
              slots := fun id =>
                if id = s then
                  { status := .catchingUp, appliedSeq := seq, needSnapshot := false, val := postVal }
                else
                  st.replica.slots id } }
  | recvLogGapOrCorrupt (st : SystemState Val) (sid : String) (s seq : Nat) (postVal : Val)
      (hSess : st.replica.sessionId = some sid)
      (hNoSnap : (st.replica.slots s).needSnapshot = false)
      (hGt : seq > (st.replica.slots s).appliedSeq) :
      Step st (.recvLog sid s seq postVal)
        { st with
          replica :=
            { st.replica with
              slots := fun id =>
                if id = s then
                  { (st.replica.slots s) with status := .offline, needSnapshot := true }
                else
                  st.replica.slots id } }
  | recvDone (st : SystemState Val) (sid : String) (targets : List (Nat × Nat))
      (hSess : st.replica.sessionId = some sid) :
      Step st (.recvDone sid targets)
        { st with
          replica :=
            { st.replica with
              slots := applyDoneTargets targets st.replica.slots } }
  | rejectStaleOrDropped (st : SystemState Val) (ev : Event Val) :
      Step st ev st

/-- Multi-step reachability (reflexive-transitive closure of `Step`). -/
inductive Reachable {Val : Type} (emptyVal : Val) : SystemState Val → Prop where
  | init : Reachable emptyVal (initState emptyVal)
  | step {s1 s2 : SystemState Val} {ev : Event Val} :
      Reachable emptyVal s1 → Step s1 ev s2 → Reachable emptyVal s2

/-- Multi-slot replica client read semantics (`GET`, `MGET`, `EXISTS`, `SCAN`). -/
inductive ClientReadResult (Val : Type) where
  | tryAgain
  | ok (vals : List Val)
  deriving Repr, DecidableEq

def evalReplicaRead {Val : Type} (rep : ReplicaView Val) (querySlots : List Nat) :
    ClientReadResult Val :=
  if querySlots.all (fun s => (rep.slots s).status == .online) then
    .ok (querySlots.map (fun s => (rep.slots s).val))
  else
    .tryAgain

/-! ### Multi-Step Safety & Convergence Proofs (Zero `sorry`) -/

theorem initState_invariant {Val : Type} (emptyVal : Val) :
    contractInvariant (initState emptyVal) := by
  refine ⟨fun _ => rfl, fun _ => Nat.le_refl 0, fun _ => rfl, ?_⟩
  intro s hOnline
  simp [initState] at hOnline

theorem applyDoneTargets_preserves {Val : Type} (targets : List (Nat × Nat))
    (slots : Nat → ReplicaSlot Val) (pub : Nat → Nat) (stateAt : Nat → Nat → Val)
    (hSeq : ∀ s, (slots s).appliedSeq ≤ pub s)
    (hVal : ∀ s, (slots s).val = stateAt s (slots s).appliedSeq)
    (hOn  : ∀ s, (slots s).status = .online → (slots s).needSnapshot = false) :
    (∀ s, (applyDoneTargets targets slots s).appliedSeq ≤ pub s) ∧
    (∀ s, (applyDoneTargets targets slots s).val = stateAt s (applyDoneTargets targets slots s).appliedSeq) ∧
    (∀ s, (applyDoneTargets targets slots s).status = .online →
          (applyDoneTargets targets slots s).needSnapshot = false) := by
  induction targets generalizing slots with
  | nil => exact ⟨hSeq, hVal, hOn⟩
  | cons hd tl ih =>
    rcases hd with ⟨s0, target⟩
    apply ih
    · intro s
      by_cases hs : s = s0
      · subst hs; simp only [↓reduceIte]
        split <;> exact hSeq s
      · simp [hs, hSeq s]
    · intro s
      by_cases hs : s = s0
      · subst hs; simp only [↓reduceIte]
        split <;> exact hVal s
      · simp [hs, hVal s]
    · intro s hOnline
      by_cases hs : s = s0
      · subst hs; simp only [↓reduceIte] at hOnline ⊢
        cases hNeed : (slots s).needSnapshot with
        | true =>
          simp only [hNeed, ↓reduceIte] at hOnline ⊢
          have hFalse := hOn s hOnline
          rw [hNeed] at hFalse
          exact hFalse
        | false =>
          simp only [Bool.false_eq_true, ↓reduceIte]
      · simp only [hs, ↓reduceIte] at hOnline ⊢
        exact hOn s hOnline

theorem step_preserves_invariant {Val : Type} {st st' : SystemState Val} {ev : Event Val}
    (hInv : contractInvariant st) (hStep : Step st ev st') :
    contractInvariant st' := by
  rcases hInv with ⟨hZero, hSeq, hVal, hOn⟩
  cases hStep with
  | masterWrite s newVal =>
    refine ⟨?_, ?_, ?_, hOn⟩
    · intro id
      by_cases hid : id = s
      · subst hid; simp [hZero id]
      · simp [hid, hZero id]
    · intro id
      by_cases hid : id = s
      · subst hid; simp only [↓reduceIte]; have := hSeq id; omega
      · simp [hid, hSeq id]
    · intro id
      by_cases hid : id = s
      · subst hid
        have hLe := hSeq id
        have hNe : (st.replica.slots id).appliedSeq ≠ st.master.publishedSeq id + 1 := by omega
        simp [hNe, hVal id]
      · simp [hid, hVal id]
  | recvBeginReset sid _ =>
    refine ⟨hZero, fun _ => Nat.zero_le _, ?_, ?_⟩
    · intro id; simp [hZero id]
    · intro id hO; simp at hO
  | recvBeginContinue _ _ _ =>
    exact ⟨hZero, hSeq, hVal, hOn⟩
  | recvSnapshotOk sid s baseSeq snapVal _ hLe hSnap =>
    refine ⟨hZero, ?_, ?_, ?_⟩
    · intro id
      by_cases hid : id = s
      · subst hid; simp [hLe]
      · simp [hid, hSeq id]
    · intro id
      by_cases hid : id = s
      · subst hid; simp [hSnap]
      · simp [hid, hVal id]
    · intro id hO
      by_cases hid : id = s
      · subst hid; simp at hO
      · simp only [hid, ↓reduceIte] at hO ⊢; exact hOn id hO
  | recvSnapshotInvalid sid s baseSeq snapVal _ =>
    refine ⟨hZero, ?_, ?_, ?_⟩
    · intro id
      by_cases hid : id = s
      · subst hid; simp [hSeq id]
      · simp [hid, hSeq id]
    · intro id
      by_cases hid : id = s
      · subst hid; simp [hVal id]
      · simp [hid, hVal id]
    · intro id hO
      by_cases hid : id = s
      · subst hid; simp at hO
      · simp only [hid, ↓reduceIte] at hO ⊢; exact hOn id hO
  | recvLogDuplicate _ _ _ _ _ _ _ =>
    exact ⟨hZero, hSeq, hVal, hOn⟩
  | recvLogApply sid s seq postVal _ _ _ hLe hPost =>
    refine ⟨hZero, ?_, ?_, ?_⟩
    · intro id
      by_cases hid : id = s
      · subst hid; simp [hLe]
      · simp [hid, hSeq id]
    · intro id
      by_cases hid : id = s
      · subst hid; simp [hPost]
      · simp [hid, hVal id]
    · intro id hO
      by_cases hid : id = s
      · subst hid; simp at hO
      · simp only [hid, ↓reduceIte] at hO ⊢; exact hOn id hO
  | recvLogGapOrCorrupt sid s seq postVal _ _ _ =>
    refine ⟨hZero, ?_, ?_, ?_⟩
    · intro id
      by_cases hid : id = s
      · subst hid; simp [hSeq id]
      · simp [hid, hSeq id]
    · intro id
      by_cases hid : id = s
      · subst hid; simp [hVal id]
      · simp [hid, hVal id]
    · intro id hO
      by_cases hid : id = s
      · subst hid; simp at hO
      · simp only [hid, ↓reduceIte] at hO ⊢; exact hOn id hO
  | recvDone sid targets _ =>
    have ⟨hS, hV, hO⟩ :=
      applyDoneTargets_preserves targets st.replica.slots st.master.publishedSeq st.master.stateAt
        hSeq hVal hOn
    exact ⟨hZero, hS, hV, hO⟩
  | rejectStaleOrDropped _ =>
    exact ⟨hZero, hSeq, hVal, hOn⟩

/-- Theorem 1 (Multi-Step Reachability Prefix Safety):
    Across ANY finite sequence of master writes, session resets, snapshot installs,
    duplicate/gapped/corrupt logs, DONE batches, and dropped frames, every replica slot
    holds an exact historical prefix of the master (`appliedSeq ≤ publishedSeq` and
    `val = master.stateAt s appliedSeq`), and no `online` slot needs a snapshot. -/
theorem reachable_prefix_safety {Val : Type} (emptyVal : Val) (st : SystemState Val)
    (hReach : Reachable emptyVal st) :
    contractInvariant st := by
  induction hReach with
  | init => exact initState_invariant emptyVal
  | step _ hStep ih => exact step_preserves_invariant ih hStep

/-- Theorem 2 (Multi-Slot Read Visibility & Prefix Fidelity):
    In every reachable state, if a multi-slot client read (`MGET`/`EXISTS`/`SCAN`) succeeds,
    every queried slot is `online` and returns an exact historical master state; if ANY
    queried slot is not `online`, the read deterministically returns `tryAgain`. -/
theorem reachable_read_contract {Val : Type} (emptyVal : Val) (st : SystemState Val)
    (hReach : Reachable emptyVal st) (querySlots : List Nat) :
    (∀ s ∈ querySlots, (st.replica.slots s).status = .online) →
    evalReplicaRead st.replica querySlots =
      .ok (querySlots.map (fun s => st.master.stateAt s (st.replica.slots s).appliedSeq)) := by
  intro hAllOn
  have ⟨_, _, hVal, _⟩ := reachable_prefix_safety emptyVal st hReach
  have hBool : querySlots.all (fun s => (st.replica.slots s).status == .online) = true := by
    rw [List.all_eq_true]
    intro s hs
    simp [hAllOn s hs]
  simp only [evalReplicaRead, hBool, ↓reduceIte]
  congr 1
  apply List.map_congr_left
  intro s _
  exact hVal s

theorem read_tryAgain_if_any_syncing {Val : Type} (rep : ReplicaView Val)
    (querySlots : List Nat) (bad : Nat)
    (hMem : bad ∈ querySlots) (hNotOn : (rep.slots bad).status ≠ .online) :
    evalReplicaRead rep querySlots = .tryAgain := by
  have hFalse : querySlots.all (fun s => (rep.slots s).status == .online) = false := by
    cases hAll : querySlots.all (fun s => (rep.slots s).status == .online) with
    | false => rfl
    | true =>
      rw [List.all_eq_true] at hAll
      have hBad := hAll bad hMem
      simp at hBad
      exact absurd hBad hNotOn
  simp [evalReplicaRead, hFalse]

/-- Theorem 3 (Session Reset Clears All Stale Online Visibility):
    After `recvBegin sid true`, no slot remains `online` and every slot resets to seq 0. -/
theorem session_reset_clears_online {Val : Type} (st st' : SystemState Val) (sid : String)
    (hReset : st' = { st with
      replica :=
        { sessionId := some sid
          slots := fun _ =>
            { status := .offline, appliedSeq := 0, needSnapshot := false, val := st.emptyVal } } }) :
    ∀ s, (st'.replica.slots s).status ≠ .online ∧ (st'.replica.slots s).appliedSeq = 0 := by
  subst hReset
  intro s
  simp

/-- Helper: snapshot-healing a finite list of slots reaches `appliedSeq = publishedSeq`,
    `needSnapshot = false` for every slot in the list. -/
theorem heal_slots_reachable {Val : Type} (emptyVal : Val) (sid : String)
    (slotList : List Nat) :
    ∀ (st : SystemState Val),
      Reachable emptyVal st →
      st.replica.sessionId = some sid →
      ∃ st' : SystemState Val,
        Reachable emptyVal st' ∧
        st'.master = st.master ∧
        st'.replica.sessionId = some sid ∧
        (∀ s ∈ slotList,
          (st'.replica.slots s).appliedSeq = st.master.publishedSeq s ∧
          (st'.replica.slots s).needSnapshot = false) ∧
        (∀ s, s ∉ slotList → st'.replica.slots s = st.replica.slots s) := by
  induction slotList with
  | nil =>
    intro st hR hS
    exact ⟨st, hR, rfl, hS, by simp, fun _ _ => rfl⟩
  | cons s0 rest ih =>
    intro st hR hS
    let snapVal := st.master.stateAt s0 (st.master.publishedSeq s0)
    let st1 : SystemState Val :=
      { st with
        replica :=
          { st.replica with
            slots := fun id =>
              if id = s0 then
                { status := .catchingUp, appliedSeq := st.master.publishedSeq s0,
                  needSnapshot := false, val := snapVal }
              else
                st.replica.slots id } }
    have hStep1 : Step st (.recvSnapshot sid s0 (st.master.publishedSeq s0) snapVal) st1 :=
      Step.recvSnapshotOk st sid s0 (st.master.publishedSeq s0) snapVal hS (Nat.le_refl _) rfl
    have hR1 : Reachable emptyVal st1 := Reachable.step hR hStep1
    have ⟨st2, hR2, hM2, hS2, hInRest, hOutRest⟩ := ih st1 hR1 hS
    refine ⟨st2, hR2, hM2, hS2, ?_, ?_⟩
    · intro s hs
      simp only [List.mem_cons] at hs
      rcases hs with rfl | hsRest
      · by_cases hIn : s ∈ rest
        · exact hInRest s hIn
        · rw [hOutRest s hIn]
          simp [st1]
      · exact hInRest s hsRest
    · intro s hNot
      simp only [List.mem_cons, not_or] at hNot
      rw [hOutRest s hNot.2]
      simp [st1, hNot.1]

theorem applyDoneTargets_sets_online {Val : Type} (targets : List (Nat × Nat)) :
    ∀ (slots : Nat → ReplicaSlot Val) (s : Nat) (t : Nat),
      (s, t) ∈ targets →
      (∀ s' t', (s', t') ∈ targets → (slots s').needSnapshot = false ∧ (slots s').appliedSeq ≥ t') →
      (applyDoneTargets targets slots s).status = .online := by
  induction targets with
  | nil =>
    intro _ _ _ hMem _
    simp at hMem
  | cons hd tl ih =>
    intro slots s t hMem hAll
    rcases hd with ⟨s0, t0⟩
    let nextSlots : Nat → ReplicaSlot Val := fun id =>
      if id = s0 then
        let cur := slots s0
        if cur.needSnapshot then cur
        else { cur with status := if cur.appliedSeq ≥ t0 then .online else .catchingUp }
      else slots id
    have hAllNext : ∀ s' t', (s', t') ∈ tl →
        (nextSlots s').needSnapshot = false ∧ (nextSlots s').appliedSeq ≥ t' := by
      intro s' t' hIn
      have ⟨hN, hG⟩ := hAll s' t' (List.mem_cons_of_mem _ hIn)
      by_cases hEq : s' = s0
      · subst hEq
        have ⟨hN0, _⟩ := hAll s' t0 (List.mem_cons_self ..)
        simp [nextSlots, hN0, hG]
      · simp [nextSlots, hEq, hN, hG]
    simp only [List.mem_cons] at hMem
    rcases hMem with hEqPair | hInTl
    · cases hEqPair
      by_cases hAlso : ∃ t', (s, t') ∈ tl
      · rcases hAlso with ⟨t', ht'⟩
        exact ih nextSlots s t' ht' hAllNext
      · -- `s` does not appear in `tl`, so `nextSlots s` is preserved through `tl`.
        have hPres : ∀ (xs : List (Nat × Nat)) (sl : Nat → ReplicaSlot Val),
            (∀ t', (s, t') ∉ xs) → applyDoneTargets xs sl s = sl s := by
          intro xs
          induction xs with
          | nil => intro sl _; rfl
          | cons p ps ihp =>
            intro sl hNone
            rcases p with ⟨p0, pt⟩
            have hNe : s ≠ p0 := fun h => hNone pt (by subst h; exact List.mem_cons_self ..)
            have hSub : ∀ t', (s, t') ∉ ps := fun t' hm => hNone t' (List.mem_cons_of_mem _ hm)
            simp only [applyDoneTargets]
            rw [ihp _ hSub]
            simp [hNe]
        simp only [applyDoneTargets]
        rw [hPres tl nextSlots (fun t' hm => hAlso ⟨t', hm⟩)]
        have ⟨hN, hG⟩ := hAll s t (List.mem_cons_self ..)
        simp [nextSlots, hN, hG]
    · exact ih nextSlots s t hInTl hAllNext

/-- Theorem 4 (Snapshot-Based Convergence Liveness — holds even with `--binlog-budget=0`):
    From ANY reachable state `st` (even after arbitrary log eviction, gaps, or session resets),
    there exists a finite reachable healing sequence (BEGIN if needed + SNAPSHOT per slot + DONE)
    bringing every slot in `slotList` to `online` with `appliedSeq = publishedSeq` and
    exact master value `master.stateAt s (publishedSeq s)`. -/
theorem convergence_for_all_slots {Val : Type} (emptyVal : Val)
    (st : SystemState Val) (hReach : Reachable emptyVal st)
    (sid : String) (hSid : sid ≠ "") (slotList : List Nat) :
    ∃ st' : SystemState Val,
      Reachable emptyVal st' ∧
      st'.master = st.master ∧
      ∀ s ∈ slotList,
        (st'.replica.slots s).status = .online ∧
        (st'.replica.slots s).appliedSeq = st.master.publishedSeq s ∧
        (st'.replica.slots s).val = st.master.stateAt s (st.master.publishedSeq s) := by
  -- Step 1: Establish a valid session (reset to `sid`).
  let st0 : SystemState Val :=
    { st with
      replica :=
        { sessionId := some sid
          slots := fun _ =>
            { status := .offline, appliedSeq := 0, needSnapshot := false, val := st.emptyVal } } }
  have hR0 : Reachable emptyVal st0 := Reachable.step hReach (Step.recvBeginReset st sid hSid)
  -- Step 2: Snapshot-heal every slot in `slotList`.
  have ⟨st1, hR1, hM1, hS1, hHealed, _⟩ :=
    heal_slots_reachable emptyVal sid slotList st0 hR0 rfl
  -- Step 3: Deliver `DONE` with each slot's target `publishedSeq s`.
  let targets := slotList.map (fun s => (s, st.master.publishedSeq s))
  let st2 : SystemState Val :=
    { st1 with replica := { st1.replica with slots := applyDoneTargets targets st1.replica.slots } }
  have hR2 : Reachable emptyVal st2 := Reachable.step hR1 (Step.recvDone st1 sid targets hS1)
  have ⟨_, _, hVal2, _⟩ := reachable_prefix_safety emptyVal st2 hR2
  refine ⟨st2, hR2, hM1, ?_⟩
  intro s hs
  have hMemT : (s, st.master.publishedSeq s) ∈ targets :=
    List.mem_map.mpr ⟨s, hs, rfl⟩
  have hAllReady : ∀ s' t', (s', t') ∈ targets →
      (st1.replica.slots s').needSnapshot = false ∧ (st1.replica.slots s').appliedSeq ≥ t' := by
    intro s' t' hIn
    rcases List.mem_map.mp hIn with ⟨s'', hs'', hPair⟩
    cases hPair
    have ⟨hEqSeq, hNoSnap⟩ := hHealed s' hs''
    exact ⟨hNoSnap, by rw [hEqSeq]; exact Nat.le_refl _⟩
  have hOnline : (st2.replica.slots s).status = .online :=
    applyDoneTargets_sets_online targets st1.replica.slots s (st.master.publishedSeq s) hMemT hAllReady
  -- `applyDoneTargets` preserves `appliedSeq`.
  have hPresSeq : ∀ (ts : List (Nat × Nat)) (sl : Nat → ReplicaSlot Val) (x : Nat),
      (applyDoneTargets ts sl x).appliedSeq = (sl x).appliedSeq := by
    intro ts
    induction ts with
    | nil => intro _ _; rfl
    | cons p ps ihp =>
      intro sl x
      rcases p with ⟨p0, pt⟩
      simp only [applyDoneTargets]
      rw [ihp]
      by_cases hx : x = p0
      · subst hx; simp only [↓reduceIte]; split <;> rfl
      · simp [hx]
  have hSeqEq : (st2.replica.slots s).appliedSeq = st.master.publishedSeq s := by
    change (applyDoneTargets targets st1.replica.slots s).appliedSeq = _
    rw [hPresSeq]
    exact (hHealed s hs).1
  have hValEq : (st2.replica.slots s).val = st.master.stateAt s (st.master.publishedSeq s) := by
    have h := hVal2 s
    rw [hSeqEq, hM1] at h
    exact h
  exact ⟨hOnline, hSeqEq, hValEq⟩

end CacheSpec.Repl

#print axioms CacheSpec.Repl.reachable_prefix_safety
#print axioms CacheSpec.Repl.reachable_read_contract
#print axioms CacheSpec.Repl.read_tryAgain_if_any_syncing
#print axioms CacheSpec.Repl.session_reset_clears_online
#print axioms CacheSpec.Repl.convergence_for_all_slots
