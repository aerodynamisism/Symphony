/* Guest function FUN_003a1c80, decompiled by Ghidra 12.2 from analysis/eboot.elf.
 * Guest address 0x3a1ccd (the libc.memcpy wrapper pass (fl) traced the head-quad write to) sits
 * inside it. Regenerate with: scripts/ghidra.sh decompile 0x3a1ccd
 * This is the guest's own code, read as evidence; a claim about a draw still comes from that
 * draw's register dump. */

void FUN_003a1c80(long param_1,undefined8 param_2,int param_3)

{
  long *plVar1;
  long lVar2;
  int iVar3;

  plVar1 = *(long **)(FUN_000018f0 + param_1);
  iVar3 = *(int *)((long)plVar1 + 0x44);
  if (*(int *)((long)plVar1 + 0x3c) <= iVar3 + param_3) {
    *(undefined4 *)((long)plVar1 + 0x44) = 0;
    iVar3 = 0;
  }
  thunk_FUN_00914b16((long)iVar3 * 0x20 + *(long *)(*plVar1 + 0x10),param_2,
                     (long)((int)plVar1[8] * param_3));
  *(int *)((long)plVar1 + 0x44) = *(int *)((long)plVar1 + 0x44) + param_3;
  FUN_006782e0(*(undefined8 *)(param_1 + 0x1908),iVar3);
  lVar2 = *(long *)(param_1 + 0x1908);
  thunk_FUN_0066fc60(lVar2 + 0xc0,lVar2,lVar2 + 0x80);
  FUN_00678460(lVar2,param_3);
  thunk_FUN_0066ff00(lVar2 + 0xc0,lVar2,lVar2 + 0x80);
  return;
}


INFO  DecompileAt.java>
