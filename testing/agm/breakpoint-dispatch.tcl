# SPDX-License-Identifier: GPL-2.0-or-later
# Drive an ordinary bp through the AGRV2K target table with no USB or network.
gdb port disabled
tcl port disabled
telnet port disabled
adapter driver dummy
transport select jtag
jtag newtap bp_test cpu -irlen 4
dap create bp_test.dap -chain-position bp_test.cpu
target create bp_test.target agrv2k -dap bp_test.dap -defer-examine

# Init registers the execution commands before examining any target. Stop in
# the JTAG hook to keep the dummy test independent of any DAP scan responses.
proc jtag_init {} { error "Breakpoint model: skip hardware examination" }
if {![catch {init}]} { error "Expected to skip dummy transport initialization" }
if {![catch {bp 0x80000000 4 hw}]} { error "Breakpoint installed on an unexamined target" }
bp
echo "AGRV2K_BREAKPOINT_DISPATCH_PASS"
shutdown
