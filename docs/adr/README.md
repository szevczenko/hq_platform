# Architecture decision records (hq_platform)

Decisions that change a platform contract (public header, Kconfig surface,
wire format) are recorded here before the code lands.

The numbering continues a workspace-level series that is not part of this
repository (0001 platform boundary, 0002 MQTT broker and contracts, 0003
screen-ctrl, 0004 repository layout); this directory keeps the records whose
implementation lives in this repository and whose evidence is a file/line audit
of this tree. Finished records are moved to `docs/archive/`.

| ADR | Title | Status |
| --- | --- | --- |
| [0002](../archive/0002-ha-product-enablement.md) | Home Assistant product enablement: verified transport, last will, dimmable light | **Closed**: G1/G2/G3 implemented, P1 (a), P2, P3 delivered, P4 deferred (owner product D3); the revision to pin is **`1f9cdc7`** (the last commit of the plan — not the `ha-enablement-closeout` tag, which names the superseded `4438042`), recorded with the run/not-run summary and the `hq_led_lamp` re-pin instruction in "Closeout (TASK-035)" |

Conventions:

* one record per decision, named `<number>-<slug>.md`;
* `Status` names the checkpoint (`Proposed`, `Accepted`, `Deferred`,
  `Superseded by NNNN`) and the task that closes it;
* the `Context`/evidence section cites file and line, so a later reader can
  re-verify the claim against the tree instead of trusting the prose;
* an implementation task references the ADR it implements, and an ADR that a
  later task changes is superseded, never rewritten in place.