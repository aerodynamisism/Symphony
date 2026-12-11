// Decompile the function that contains each address given on the command line, and name its
// callers. Symphony's own addresses are guest virtual addresses, which the imported image keeps:
// analysis/eboot.elf maps PT_LOAD 0 at vaddr 0, so a guest address is also a Ghidra address.
//
// Usage (through scripts/ghidra.sh):
//   scripts/ghidra.sh decompile 0x3a1ccd 0x3a888889
//
// Runs as a Ghidra postScript, so `currentProgram` is the imported eboot image.
//@category Symphony
//@keybinding
//@menupath
//@toolbar

import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Reference;

public class DecompileAt extends GhidraScript {

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length == 0) {
            println("[ghidra] no address given; pass guest virtual addresses, e.g. 0x3a1ccd");
            return;
        }
        DecompInterface decompiler = new DecompInterface();
        decompiler.toggleCCode(true);
        decompiler.toggleSyntaxTree(true);
        if (!decompiler.openProgram(currentProgram)) {
            println("[ghidra] the decompiler refused this program: " + decompiler.getLastMessage());
            return;
        }
        for (String arg : args) {
            long value = Long.decode(arg.startsWith("0x") ? arg : "0x" + arg);
            Address at = toAddr(value);
            Function function = getFunctionContaining(at);
            if (function == null) {
                println("[ghidra] " + at + ": not inside a function");
                continue;
            }
            println("[ghidra] " + at + " is inside " + function.getName() + " at "
                    + function.getEntryPoint() + " (" + function.getBody().getNumAddresses()
                    + " bytes)");
            Reference[] callers = getReferencesTo(function.getEntryPoint());
            int shown = 0;
            for (Reference ref : callers) {
                if (shown >= 8) {
                    break;
                }
                Function caller = getFunctionContaining(ref.getFromAddress());
                println("[ghidra]   called from " + ref.getFromAddress() + " in "
                        + (caller != null ? caller.getName() : "(no function)"));
                shown++;
            }
            DecompileResults results = decompiler.decompileFunction(function, 90, monitor);
            if (!results.decompileCompleted()) {
                println("[ghidra]   decompile failed: " + results.getErrorMessage());
                continue;
            }
            println(results.getDecompiledFunction().getC());
        }
        // The image's size, so a later pass can tell a full analysis from a partial one.
        println("[ghidra] functions in the image: " + currentProgram.getFunctionManager()
                .getFunctionCount());
        decompiler.dispose();
    }
}
