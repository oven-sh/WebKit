//@ requireOptions("--useDollarVM=true")
//@ runDefault

// The pool of helper threads keeps no count of the VMs that have JavaScript on their stacks (HelperThreadPool::didEnterVM()):
// an entry into a VM and an exit write no word that another thread writes, and take no lock.

const numberOfAgents = 3;
const spinning = 0;
const mayLeave = 1;
const state = new Int32Array(new SharedArrayBuffer(8));

for (let i = 0; i < numberOfAgents; ++i) {
    $.agent.start(`
        $.agent.receiveBroadcast(buffer => {
            const state = new Int32Array(buffer);
            Atomics.add(state, ${spinning}, 1);
            while (!Atomics.load(state, ${mayLeave})) { }
            $.agent.leaving();
        });
    `);
}
$.agent.broadcast(state.buffer);
while (Atomics.load(state, spinning) < numberOfAgents) { }

// Every agent is inside its VM now, and so is this thread.
const counted = $vm.helperThreadPoolStatistics().enteredVMs;
Atomics.store(state, mayLeave, 1);

if (counted !== 0)
    throw new Error(`The pool counts ${counted} VMs that run JavaScript`);
