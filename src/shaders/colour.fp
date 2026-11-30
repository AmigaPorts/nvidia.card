/* SPDX-License-Identifier: MPL-2.0 */
interp $r4 v[0x0];
rcp f32 $r4 $r4;
interp $r0 v[0x4] $r4;
interp $r1 v[0x8] $r4;
interp $r2 v[0xc] $r4;
interp $r3 v[0x10] $r4;
exit mov b32 $r3 $r3;
