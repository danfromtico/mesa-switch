# CI recognition of the owner's recorded approval

The owner requested that CI recognize the manual acceptance already recorded in
`owner-acceptance.json`. The policy registers only qualification SHA-256
`8de331799e5715a4c176468e186ebc92c1e68aa04a84b8abae884e2bd328cc89`
and approval SHA-256
`40d00235fcaa440c4b49a69bd6ab364d6d97d29c7907d58ab65a35df98d7bfe5`.
The original documents and selected driver bytes are unchanged.

The exception accepts the listed existing open faults without closing them.
It still checks the original qualification, source ancestry, changed paths,
component hashes, one-time trial, hardware case files and prior baseline.
A new source, altered evidence, missing approval or additional open fault is
not covered. Other qualifications continue through the ordinary promotion gate.

CI checks both the proposed history with the preceding trusted verifier and the
current selected baseline. The owner approval receipt is retained by the Git
publication checker alongside the hardware evidence. No Switch operation or
driver rebuild is required for this CI policy change.
