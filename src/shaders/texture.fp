/* SPDX-License-Identifier: MPL-2.0 */
interp $r12 v[0x0];
rcp f32 $r12 $r12;
interp $r4 v[0x4] $r12;
interp $r5 v[0x8] $r12;
interp $r6 v[0xc] $r12;
interp $r7 v[0x10] $r12;
interp $r0 v[0x14] $r12;
interp $r1 v[0x18] $r12;
texauto live $r0:$r1:$r2:$r3 $t0 $s0 $r0:$r1 0x0 0x0 0x0;
mul rn f32 $r0 $r0 $r4;
mul rn f32 $r1 $r1 $r5;
mul rn f32 $r2 $r2 $r6;
exit mul rn f32 $r3 $r3 $r7;
