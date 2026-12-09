# Architecture decision records (hq_platform)

Decisions that change a platform contract (public header, Kconfig surface,
wire format) are recorded here before the code lands.

The numbering continues the workspace-level series in
`hq_workspace/c4_model/decisions/` (0001 platform boundary, 0002 MQTT broker
and contracts, 0003 screen-ctrl, 0004 repository layout); this directory keeps
the records whose implementation lives in this repository and whose evidence is
a file/line audit of this tree.

| ADR | Title | Status |
| --- | --- | --- |
| [0002](0002-ha-product-enablement.md) | Home Assistant product enablement: verified transport, last will, dimmable light | Accepted for the audit (TASK-027); the P1–P3 designs await approval in TASK-028, P4 (OTA) deferred |

Conventions:

* one record per decision, named `<number>-<slug>.md`;
* `Status` names the checkpoint (`Proposed`, `Accepted`, `Deferred`,
  `Superseded by NNNN`) and the task that closes it;
* the `Context`/evidence section cites file and line, so a later reader can
  re-verify the claim against the tree instead of trusting the prose;
* an implementation task references the ADR it implements, and an ADR that a
  later task changes is superseded, never rewritten in place.