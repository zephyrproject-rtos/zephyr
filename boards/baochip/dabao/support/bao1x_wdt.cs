//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Timers
{
    // The watchdog of the bao1x, the watchdog of the Arm Cortex-M System Design Kit: a
    // 32-bit down counter that counts while its interrupt is enabled. At zero it raises
    // the interrupt and starts again from the load value. At zero with the interrupt still
    // raised it resets the machine, if the reset is enabled. The identification registers
    // are not modelled.
    public class Bao1x_Watchdog : BasicDoubleWordPeripheral, IKnownSize
    {
        public Bao1x_Watchdog(IMachine machine, ulong frequency) : base(machine)
        {
            IRQ = new GPIO();
            timer = new LimitTimer(machine.ClockSource, (uint)frequency, this, "watchdog", uint.MaxValue,
                Direction.Descending, false, WorkMode.Periodic, true, true);
            timer.LimitReached += OnLimitReached;
            DefineRegisters();
        }

        public override void WriteDoubleWord(long offset, uint value)
        {
            if(locked && offset != (long)Registers.Lock)
            {
                this.Log(LogLevel.Warning, "Write of 0x{0:X} to the locked register 0x{1:X} ignored", value, offset);
                return;
            }
            base.WriteDoubleWord(offset, value);
        }

        public override void Reset()
        {
            base.Reset();
            timer.Reset();
            locked = false;
            Update();
        }

        public GPIO IRQ { get; }

        public long Size => 0x1000;

        private void OnLimitReached()
        {
            if(interrupt.Value && resetEnabled.Value)
            {
                this.Log(LogLevel.Warning, "The watchdog resets the machine");
                timer.Enabled = false;
                machine.RequestReset();
                return;
            }
            interrupt.Value = true;
            Update();
        }

        private void Update()
        {
            if(testMode.Value)
            {
                IRQ.Set(testInterrupt.Value);
                if(testReset.Value)
                {
                    this.Log(LogLevel.Warning, "The watchdog resets the machine, from its test register");
                    machine.RequestReset();
                }
                return;
            }
            IRQ.Set(interrupt.Value && interruptEnabled.Value);
        }

        private void SyncTime()
        {
            if(machine.SystemBus.TryGetCurrentCPU(out var cpu))
            {
                cpu.SyncTime();
            }
        }

        private void DefineRegisters()
        {
            Registers.Load.Define(this, 0xFFFFFFFF)
                .WithValueField(0, 32, name: "LOAD",
                    valueProviderCallback: _ => timer.Limit,
                    writeCallback: (_, value) =>
                    {
                        if(value == 0)
                        {
                            this.Log(LogLevel.Warning, "A load value of zero is not modelled, taking one");
                            value = 1;
                        }
                        // The count starts again from the new value
                        timer.Limit = value;
                    });

            Registers.Value.Define(this, 0xFFFFFFFF)
                .WithValueField(0, 32, FieldMode.Read, name: "VALUE", valueProviderCallback: _ =>
                {
                    SyncTime();
                    return timer.Value;
                });

            Registers.Control.Define(this)
                .WithFlag(0, out interruptEnabled, name: "INTEN", changeCallback: (_, value) =>
                {
                    // The count starts from the load value when the interrupt gets enabled
                    if(value)
                    {
                        timer.ResetValue();
                    }
                    timer.Enabled = value;
                })
                .WithFlag(1, out resetEnabled, name: "RESEN")
                .WithReservedBits(2, 30)
                .WithWriteCallback((_, __) => Update());

            Registers.InterruptClear.Define(this)
                .WithValueField(0, 32, FieldMode.Write, name: "INTCLR")
                .WithWriteCallback((_, __) =>
                {
                    interrupt.Value = false;
                    timer.ResetValue();
                    Update();
                });

            Registers.RawInterruptStatus.Define(this)
                .WithFlag(0, out interrupt, FieldMode.Read, name: "RIS")
                .WithReservedBits(1, 31);

            Registers.InterruptStatus.Define(this)
                .WithFlag(0, FieldMode.Read, name: "MIS",
                    valueProviderCallback: _ => interrupt.Value && interruptEnabled.Value)
                .WithReservedBits(1, 31);

            // A write of the key lets the other registers be written, any other write locks
            // them. Bit 0 reads as one while they are locked.
            Registers.Lock.Define(this)
                .WithValueField(0, 32, name: "LOCK",
                    valueProviderCallback: _ => locked ? 1u : 0u,
                    writeCallback: (_, value) => locked = value != UnlockKey);

            Registers.TestControl.Define(this)
                .WithFlag(0, out testMode, name: "ITEN")
                .WithReservedBits(1, 31)
                .WithWriteCallback((_, __) => Update());

            Registers.TestOutput.Define(this)
                .WithFlag(0, out testReset, FieldMode.Write, name: "WDOGRES")
                .WithFlag(1, out testInterrupt, FieldMode.Write, name: "WDOGINT")
                .WithReservedBits(2, 30)
                .WithWriteCallback((_, __) => Update());
        }

        private IFlagRegisterField interruptEnabled;
        private IFlagRegisterField resetEnabled;
        private IFlagRegisterField interrupt;
        private IFlagRegisterField testMode;
        private IFlagRegisterField testReset;
        private IFlagRegisterField testInterrupt;
        private bool locked;

        private readonly LimitTimer timer;

        private const uint UnlockKey = 0x1ACCE551;

        private enum Registers
        {
            Load = 0x000,
            Value = 0x004,
            Control = 0x008,
            InterruptClear = 0x00C,
            RawInterruptStatus = 0x010,
            InterruptStatus = 0x014,
            Lock = 0xC00,
            TestControl = 0xF00,
            TestOutput = 0xF04,
        }
    }
}
