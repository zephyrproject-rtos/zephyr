//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using System;

using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Timers
{
    // A timer unit of the bao1x: two 32-bit up counters, each with a compare register, a
    // prescaler and the choice between the clock of the bus and a reference clock. A
    // counter that matches its compare value raises its interrupt for that count, which
    // the model makes a pulse. Inputs 0 and 1 of the peripheral are the events that start
    // the counters. The 64-bit mode, in which the high counter extends the low one, is not
    // modelled.
    public class Bao1x_ATimer : BasicDoubleWordPeripheral, IKnownSize, IGPIOReceiver
    {
        public Bao1x_ATimer(IMachine machine, ulong frequency, ulong referenceFrequency) : base(machine)
        {
            this.frequency = frequency;
            this.referenceFrequency = referenceFrequency;

            IRQ0 = new GPIO();
            IRQ1 = new GPIO();
            irqs = new[] { IRQ0, IRQ1 };

            timers = new ComparingTimer[NumberOfTimers];
            interruptEnabled = new IFlagRegisterField[NumberOfTimers];
            compareClear = new IFlagRegisterField[NumberOfTimers];
            oneShot = new IFlagRegisterField[NumberOfTimers];
            prescalerEnabled = new IFlagRegisterField[NumberOfTimers];
            referenceClock = new IFlagRegisterField[NumberOfTimers];
            prescaler = new IValueRegisterField[NumberOfTimers];

            for(var i = 0; i < NumberOfTimers; i++)
            {
                DefineTimer(i);
            }
        }

        public void OnGPIO(int number, bool value)
        {
            if(number < 0 || number >= NumberOfTimers)
            {
                this.Log(LogLevel.Warning, "The unit has no input {0}", number);
                return;
            }
            if(value)
            {
                timers[number].Enabled = true;
            }
        }

        public override void Reset()
        {
            base.Reset();
            for(var i = 0; i < NumberOfTimers; i++)
            {
                timers[i].Reset();
                UpdateClock(i);
            }
        }

        public GPIO IRQ0 { get; }

        public GPIO IRQ1 { get; }

        public long Size => 0x28;

        private void DefineTimer(int i)
        {
            timers[i] = new ComparingTimer(machine.ClockSource, (uint)frequency, this, $"timer{i}", uint.MaxValue,
                Direction.Ascending, false, WorkMode.Periodic, true, 0);
            timers[i].CompareReached += () => OnCompareReached(i);

            var config = ((Registers)((long)Registers.ConfigLow + 4 * i)).Define(this)
                .WithFlag(0, name: "EN",
                    valueProviderCallback: _ => timers[i].Enabled,
                    writeCallback: (_, value) => timers[i].Enabled = value)
                // Clears the count, then itself
                .WithFlag(1, name: "RST",
                    valueProviderCallback: _ => false,
                    writeCallback: (_, value) =>
                    {
                        if(value)
                        {
                            timers[i].Value = 0;
                        }
                    })
                .WithFlag(2, out interruptEnabled[i], name: "IRQEN")
                // The unit keeps the bit and does nothing with it
                .WithFlag(3, name: "IEM")
                .WithFlag(4, out compareClear[i], name: "MODE")
                .WithFlag(5, out oneShot[i], name: "ONE_S")
                .WithFlag(6, out prescalerEnabled[i], name: "PEN")
                .WithFlag(7, out referenceClock[i], name: "CCFG")
                .WithValueField(8, 8, out prescaler[i], name: "PVAL")
                .WithReservedBits(16, 15)
                .WithFlag(31, name: "CASC", writeCallback: (_, value) =>
                {
                    if(value && i == 0)
                    {
                        this.Log(LogLevel.Warning, "The 64-bit mode is not modelled");
                    }
                })
                .WithWriteCallback((_, __) => UpdateClock(i));

            ((Registers)((long)Registers.CounterLow + 4 * i)).Define(this)
                .WithValueField(0, 32, name: "CNT",
                    valueProviderCallback: _ =>
                    {
                        if(machine.SystemBus.TryGetCurrentCPU(out var cpu))
                        {
                            cpu.SyncTime();
                        }
                        return timers[i].Value;
                    },
                    writeCallback: (_, value) => timers[i].Value = value);

            ((Registers)((long)Registers.CompareLow + 4 * i)).Define(this)
                .WithValueField(0, 32, name: "CMP",
                    valueProviderCallback: _ => timers[i].Compare,
                    writeCallback: (_, value) => timers[i].Compare = value);

            // A write of any value starts the counter
            ((Registers)((long)Registers.StartLow + 4 * i)).Define(this)
                .WithValueField(0, 32, FieldMode.Write, name: "START")
                .WithWriteCallback((_, __) => timers[i].Enabled = true);

            // A write of any value clears the count
            ((Registers)((long)Registers.ResetLow + 4 * i)).Define(this)
                .WithValueField(0, 32, FieldMode.Write, name: "RESET")
                .WithWriteCallback((_, __) => timers[i].Value = 0);
        }

        // The types of the frequency and of the divider of a timer differ between the
        // releases of Renode: take the type from the property.
        private static T Like<T>(T property, ulong value)
        {
            return (T)Convert.ChangeType(value, typeof(T));
        }

        private void UpdateClock(int i)
        {
            timers[i].Frequency = Like(timers[i].Frequency, referenceClock[i].Value ? referenceFrequency : frequency);
            timers[i].Divider = Like(timers[i].Divider, prescalerEnabled[i].Value ? prescaler[i].Value + 1 : 1);
        }

        private void OnCompareReached(int i)
        {
            if(interruptEnabled[i].Value)
            {
                irqs[i].Blink();
            }
            if(compareClear[i].Value)
            {
                timers[i].Value = 0;
            }
            if(oneShot[i].Value)
            {
                timers[i].Enabled = false;
            }
        }

        private readonly ComparingTimer[] timers;
        private readonly GPIO[] irqs;
        private readonly IFlagRegisterField[] interruptEnabled;
        private readonly IFlagRegisterField[] compareClear;
        private readonly IFlagRegisterField[] oneShot;
        private readonly IFlagRegisterField[] prescalerEnabled;
        private readonly IFlagRegisterField[] referenceClock;
        private readonly IValueRegisterField[] prescaler;
        private readonly ulong frequency;
        private readonly ulong referenceFrequency;

        private const int NumberOfTimers = 2;

        private enum Registers : long
        {
            ConfigLow = 0x00,
            ConfigHigh = 0x04,
            CounterLow = 0x08,
            CounterHigh = 0x0C,
            CompareLow = 0x10,
            CompareHigh = 0x14,
            StartLow = 0x18,
            StartHigh = 0x1C,
            ResetLow = 0x20,
            ResetHigh = 0x24,
        }
    }
}
