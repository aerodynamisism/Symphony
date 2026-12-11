// Find the guest strings that contain a substring and name the function each one is used in.
// This is the fast way into an unfamiliar engine: an error message or a format string usually sits
// in the function that builds the thing you are chasing, and the guest keeps those strings in
// .rodata where Ghidra has already typed them.
//
// Usage (through scripts/ghidra.sh):
//   scripts/ghidra.sh findstring "render target"
//
// The match is a plain substring, case-insensitive, and the scan is over Ghidra's defined string
// data, so it finds what the loader typed as a string, not ASCII runs inside code.
//@category Symphony
//@keybinding
//@menupath
//@toolbar

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.data.StringDataInstance;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.DataIterator;
import ghidra.program.model.listing.Function;

public class SearchString extends GhidraScript {

    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length == 0) {
            println("[ghidra] no substring given; usage: findstring <text>");
            return;
        }
        String needle = args[0].toLowerCase();
        int hits = 0;
        DataIterator it = currentProgram.getListing().getDefinedData(true);
        while (it.hasNext() && hits < 40) {
            Data data = it.next();
            StringDataInstance s = StringDataInstance.getStringDataInstance(data);
            if (s == null || s.getStringValue() == null) {
                continue;
            }
            String value = s.getStringValue().replaceAll("\\s+", " ");
            if (!value.toLowerCase().contains(needle)) {
                continue;
            }
            Address at = data.getAddress();
            Function owner = getFunctionContaining(at);
            println("[ghidra] " + at + "  " + (owner != null ? owner.getName() : "(no function)")
                    + "  \"" + (value.length() > 90 ? value.substring(0, 90) + "..." : value) + "\"");
            hits++;
        }
        println("[ghidra] " + hits + " string(s) matched \"" + args[0] + "\"");
    }
}
