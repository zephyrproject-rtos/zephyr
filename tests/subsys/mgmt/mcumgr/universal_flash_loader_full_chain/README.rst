:orphan:

Prerequisites
*************

On Qualcomm boards, this test requires the jumpers to be placed in this configuration:

J3:
1 ● |̅●̅||̅●̅||̅●̅||̅●̅||̅●̅||̅●̅||̅●̅||̅●̅|17
2 ● |̲●̲||̲●̲||̲●̲||̲●̲||̲●̲||̲●̲||̲●̲||̲●̲|18

J4:
1|̅●̅|[●  ●] ● [●  ●] ●  ● |̅●̅|17
2|̲●̲|[●  ●] ●  ● [●  ●] ● |̲●̲|18

Or the linux port handling will break the tests by either hanging reset assertion or forcing
a ISP boot.

Additionally for most HIL setups it requires a custom flash handling script and ``--flash-before``.
