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
    // The PWM of the bao1x: four 16-bit timers, each with a prescaler and four comparators
    // that make one output each. A timer counts from the start to the end of its
    // thresholds and back to the start, or up and down between them. A comparator changes
    // its output after the count at its threshold and, for some of its modes, at the end
    // of the period.
    //
    // The model keeps the registers, the counts and the events. It does not drive the
    // outputs as pins: GetFrequency and GetDutyCycle tell what a channel puts out, and a
    // change of it is logged. Channel 4 * t + c is output c of timer t. An event is the
    // rising edge of the output that the event register selects, which the model raises
    // at the end of each period of that output in which it rises. A timer that counts the
    // edges or the levels of a pin, and the filters of the outputs, are not modelled.
    public class Bao1x_PWM : BasicDoubleWordPeripheral, IKnownSize
    {
        public Bao1x_PWM(IMachine machine, ulong frequency, ulong lowSpeedFrequency) : base(machine)
        {
            this.frequency = frequency;
            this.lowSpeedFrequency = lowSpeedFrequency;

            IRQ0 = new GPIO();
            IRQ1 = new GPIO();
            IRQ2 = new GPIO();
            IRQ3 = new GPIO();
            irqs = new[] { IRQ0, IRQ1, IRQ2, IRQ3 };

            timers = new Timer[NumberOfTimers];
            for(var i = 0; i < NumberOfTimers; i++)
            {
                timers[i] = new Timer(this, i);
            }
            eventSelect = new IValueRegisterField[NumberOfTimers];

            Registers.EventConfig.Define(this)
                .WithValueField(0, 4, out eventSelect[0], name: "SEL0")
                .WithValueField(4, 4, out eventSelect[1], name: "SEL1")
                .WithValueField(8, 4, out eventSelect[2], name: "SEL2")
                .WithValueField(12, 4, out eventSelect[3], name: "SEL3")
                .WithValueField(16, 4, out eventEnable, name: "ENA")
                .WithReservedBits(20, 12)
                .WithWriteCallback((_, __) => UpdateEvents());

            Registers.ClockEnable.Define(this)
                .WithValueField(0, 4, out clockEnable, name: "CG")
                .WithReservedBits(4, 28)
                .WithWriteCallback((_, __) =>
                {
                    foreach(var timer in timers)
                    {
                        timer.UpdateClock();
                    }
                });
        }

        public override void Reset()
        {
            base.Reset();
            foreach(var timer in timers)
            {
                timer.Reset();
            }
        }

        // The frequency of a channel in Hz, or zero while its timer does not count
        public double GetFrequency(int channel)
        {
            return timers[channel / ChannelsPerTimer].OutputFrequency;
        }

        // The part of the period for which a channel is high, from 0 to 1. A channel whose
        // output toggles once a period is high for half of twice the period.
        public double GetDutyCycle(int channel)
        {
            return timers[channel / ChannelsPerTimer].GetDutyCycle(channel % ChannelsPerTimer);
        }

        public GPIO IRQ0 { get; }

        public GPIO IRQ1 { get; }

        public GPIO IRQ2 { get; }

        public GPIO IRQ3 { get; }

        public long Size => 0x150;

        private void UpdateEvents()
        {
            foreach(var timer in timers)
            {
                timer.UpdateEvents();
            }
        }

        private bool ClockEnabled(int timer)
        {
            return (clockEnable.Value & (1u << timer)) != 0;
        }

        // Whether an event is taken from the given output
        private bool EventWanted(int channel)
        {
            for(var i = 0; i < NumberOfTimers; i++)
            {
                if((eventEnable.Value & (1u << i)) != 0 && (int)eventSelect[i].Value == channel)
                {
                    return true;
                }
            }
            return false;
        }

        private void RaiseEvents(int channel)
        {
            for(var i = 0; i < NumberOfTimers; i++)
            {
                if((eventEnable.Value & (1u << i)) != 0 && (int)eventSelect[i].Value == channel)
                {
                    irqs[i].Blink();
                }
            }
        }

        private IValueRegisterField eventEnable;
        private IValueRegisterField clockEnable;

        private readonly Timer[] timers;
        private readonly GPIO[] irqs;
        private readonly IValueRegisterField[] eventSelect;
        private readonly ulong frequency;
        private readonly ulong lowSpeedFrequency;

        private const int NumberOfTimers = 4;
        private const int ChannelsPerTimer = 4;

        private class Timer
        {
            public Timer(Bao1x_PWM parent, int index)
            {
                this.parent = parent;
                this.index = index;

                counter = new LimitTimer(parent.machine.ClockSource, (uint)parent.frequency, parent, $"timer{index}", 1,
                    Direction.Ascending, false, WorkMode.Periodic, false, true);
                counter.LimitReached += OnPeriod;

                channelThreshold = new IValueRegisterField[ChannelsPerTimer];
                channelMode = new IValueRegisterField[ChannelsPerTimer];
                outputs = new bool[ChannelsPerTimer];
                reported = new string[ChannelsPerTimer];

                DefineRegisters();
            }

            public void Reset()
            {
                counter.Reset();
                active = false;
                updatePending = false;
                start = 0;
                end = 0;
                sawtooth = true;
                for(var i = 0; i < ChannelsPerTimer; i++)
                {
                    outputs[i] = false;
                    reported[i] = null;
                }
            }

            // The types of the frequency and of the divider of a timer differ between the
            // releases of Renode: take the type from the property.
            private static T Like<T>(T property, ulong value)
            {
                return (T)Convert.ChangeType(value, typeof(T));
            }

            public void UpdateClock()
            {
                counter.Frequency = Like(counter.Frequency, lowSpeedClock.Value
                    ? parent.lowSpeedFrequency / (2 * (prefd.Value + 1))
                    : parent.frequency);
                counter.Divider = Like(counter.Divider, prescaler.Value + 1);
                counter.Enabled = active && parent.ClockEnabled(index);
                Report();
            }

            public void UpdateEvents()
            {
                var wanted = updatePending;
                for(var i = 0; i < ChannelsPerTimer; i++)
                {
                    wanted |= parent.EventWanted(index * ChannelsPerTimer + i);
                }
                counter.EventEnabled = wanted;
            }

            public double GetDutyCycle(int channel)
            {
                var th = (uint)channelThreshold[channel].Value;
                var counts = Counts;
                // The count at which the comparator matches, as a part of the period
                var match = (th >= start && th < end) ? (double)(th - start + 1) / counts : -1;

                if(!sawtooth)
                {
                    this.parent.Log(LogLevel.Warning, "The duty cycle of a timer that counts up and down is not modelled");
                    return 0;
                }
                switch((Mode)channelMode[channel].Value)
                {
                case Mode.Set:
                    return (th >= start && th <= end) ? 1 : 0;
                case Mode.Clear:
                    return 0;
                case Mode.SetClear:
                    return match < 0 ? ((th == end) ? 1 : 0) : 1 - match;
                case Mode.ClearSet:
                    return match < 0 ? ((th == end) ? 0 : 1) : match;
                default:
                    return 0.5;
                }
            }

            public double OutputFrequency => counter.Enabled
                ? (double)counter.Frequency / counter.Divider / Counts
                : 0;

            // Counts in a period
            private uint Counts => sawtooth ? end - start + 1 : System.Math.Max(2 * (end - start), 1);

            private void Load()
            {
                start = (uint)thresholdStart.Value;
                end = (uint)thresholdEnd.Value;
                sawtooth = sawtoothConfig.Value;
                if(end < start)
                {
                    this.parent.Log(LogLevel.Warning, "Timer {0} has its end before its start, which is not modelled", index);
                    end = start;
                }
                updatePending = false;
                counter.Limit = Counts;
                UpdateEvents();
                Report();
            }

            private void OnPeriod()
            {
                if(updatePending)
                {
                    Load();
                }
                for(var i = 0; i < ChannelsPerTimer; i++)
                {
                    if(Step(i))
                    {
                        parent.RaiseEvents(index * ChannelsPerTimer + i);
                    }
                }
            }

            // Takes an output through one period, and tells whether it rose
            private bool Step(int channel)
            {
                var th = (uint)channelThreshold[channel].Value;
                var mode = (Mode)channelMode[channel].Value;
                var match = th >= start && th <= end;
                var atEnd = th == end;
                var was = outputs[channel];
                var value = was;
                var rose = false;

                if(match)
                {
                    switch(mode)
                    {
                    case Mode.Set:
                    case Mode.SetClear:
                        value = true;
                        break;
                    case Mode.Clear:
                    case Mode.ClearSet:
                        value = false;
                        break;
                    case Mode.Toggle:
                    case Mode.ToggleClear:
                    case Mode.ToggleSet:
                        value = !value;
                        break;
                    }
                    rose |= value && !was;
                    was = value;
                }
                // The match comes first where the threshold is the end of the period
                if(!(match && atEnd))
                {
                    switch(mode)
                    {
                    case Mode.SetClear:
                    case Mode.ToggleClear:
                        value = false;
                        break;
                    case Mode.ClearSet:
                    case Mode.ToggleSet:
                        value = true;
                        break;
                    }
                    rose |= value && !was;
                }
                outputs[channel] = value;
                return rose;
            }

            private void Report()
            {
                if(!counter.Enabled)
                {
                    return;
                }
                for(var i = 0; i < ChannelsPerTimer; i++)
                {
                    var text = string.Format("{0:0.###} Hz, {1:0.##} % high", OutputFrequency, 100 * GetDutyCycle(i));
                    if(text != reported[i])
                    {
                        reported[i] = text;
                        this.parent.Log(LogLevel.Info, "PWM{0}[{1}]: {2}", index, i, text);
                    }
                }
            }

            private uint Count
            {
                get
                {
                    if(parent.machine.SystemBus.TryGetCurrentCPU(out var cpu))
                    {
                        cpu.SyncTime();
                    }
                    var phase = (uint)counter.Value;
                    var span = end - start;
                    return (sawtooth || phase <= span) ? start + phase : end - (phase - span);
                }
            }

            private void DefineRegisters()
            {
                var offset = 0x40 * index;

                // The commands last for one cycle of the clock and read as zero
                parent.RegistersCollection.DefineRegister(offset + (long)Registers.Command)
                    .WithFlag(0, FieldMode.Write, name: "START", writeCallback: (_, value) =>
                    {
                        if(!value || !parent.ClockEnabled(index))
                        {
                            return;
                        }
                        if(!active)
                        {
                            // A stopped timer takes all of its registers and starts over
                            active = true;
                            for(var i = 0; i < ChannelsPerTimer; i++)
                            {
                                outputs[i] = false;
                            }
                            Load();
                            counter.ResetValue();
                        }
                        UpdateClock();
                    })
                    .WithFlag(1, FieldMode.Write, name: "STOP", writeCallback: (_, value) =>
                    {
                        if(value && parent.ClockEnabled(index))
                        {
                            active = false;
                            UpdateClock();
                        }
                    })
                    .WithFlag(2, FieldMode.Write, name: "UPDATE", writeCallback: (_, value) =>
                    {
                        if(!value || !parent.ClockEnabled(index))
                        {
                            return;
                        }
                        if(active)
                        {
                            // A running timer takes its thresholds at the end of its period
                            updatePending = true;
                            UpdateEvents();
                        }
                        else
                        {
                            Load();
                        }
                    })
                    .WithFlag(3, FieldMode.Write, name: "RESET", writeCallback: (_, value) =>
                    {
                        if(value && parent.ClockEnabled(index))
                        {
                            for(var i = 0; i < ChannelsPerTimer; i++)
                            {
                                outputs[i] = false;
                            }
                            Load();
                            counter.ResetValue();
                        }
                    })
                    .WithFlag(4, FieldMode.Write, name: "ARM", writeCallback: (_, value) =>
                    {
                        if(value)
                        {
                            this.parent.Log(LogLevel.Warning, "Timer {0}: counting the edges of a pin is not modelled", index);
                        }
                    })
                    .WithReservedBits(5, 27);

                parent.RegistersCollection.DefineRegister(offset + (long)Registers.Config, 0x1000)
                    .WithValueField(0, 8, name: "INSEL")
                    .WithValueField(8, 3, name: "MODE", writeCallback: (_, value) =>
                    {
                        if(value != 0)
                        {
                            this.parent.Log(LogLevel.Warning, "Timer {0}: input mode {1} is not modelled, the timer counts its clock", index, value);
                        }
                    })
                    .WithFlag(11, out lowSpeedClock, name: "CLKSEL")
                    .WithFlag(12, out sawtoothConfig, name: "UPDOWNSEL")
                    .WithReservedBits(13, 3)
                    .WithValueField(16, 8, out prescaler, name: "PRESC")
                    .WithReservedBits(24, 8)
                    .WithWriteCallback((_, __) =>
                    {
                        // A running timer takes the prescaler at its next count
                        if(active)
                        {
                            UpdateClock();
                        }
                    });

                parent.RegistersCollection.DefineRegister(offset + (long)Registers.Threshold)
                    .WithValueField(0, 16, out thresholdStart, name: "TH_LO")
                    .WithValueField(16, 16, out thresholdEnd, name: "TH_HI");

                for(var i = 0; i < ChannelsPerTimer; i++)
                {
                    // A running timer takes the threshold and the mode of a channel at its next count
                    parent.RegistersCollection.DefineRegister(offset + (long)Registers.ChannelThreshold + 4 * i)
                        .WithValueField(0, 16, out channelThreshold[i], name: "TH")
                        .WithValueField(16, 3, out channelMode[i], name: "MODE")
                        .WithReservedBits(19, 13)
                        .WithWriteCallback((_, __) => Report());

                    parent.RegistersCollection.DefineRegister(offset + (long)Registers.ChannelLut + 4 * i)
                        .WithValueField(0, 16, name: "LUT")
                        .WithValueField(16, 2, name: "FLT")
                        .WithReservedBits(18, 14)
                        .WithWriteCallback((_, value) =>
                        {
                            if(value != 0)
                            {
                                this.parent.Log(LogLevel.Warning, "Timer {0}: the filters of the outputs are not modelled", index);
                            }
                        });
                }

                parent.RegistersCollection.DefineRegister(offset + (long)Registers.Counter)
                    .WithValueField(0, 16, FieldMode.Read, name: "COUNTER", valueProviderCallback: _ => Count)
                    .WithReservedBits(16, 16);

                // The low speed clock changes level every PREFD + 1 cycles of the system clock
                parent.RegistersCollection.DefineRegister((long)Registers.Prefd + 4 * index)
                    .WithValueField(0, 10, out prefd, name: "PREFD")
                    .WithReservedBits(10, 22)
                    .WithWriteCallback((_, __) => UpdateClock());
            }

            private IFlagRegisterField lowSpeedClock;
            private IFlagRegisterField sawtoothConfig;
            private IValueRegisterField prescaler;
            private IValueRegisterField thresholdStart;
            private IValueRegisterField thresholdEnd;
            private IValueRegisterField prefd;
            private bool active;
            private bool updatePending;
            private bool sawtooth = true;
            private uint start;
            private uint end;

            private readonly Bao1x_PWM parent;
            private readonly int index;
            private readonly LimitTimer counter;
            private readonly IValueRegisterField[] channelThreshold;
            private readonly IValueRegisterField[] channelMode;
            private readonly bool[] outputs;
            private readonly string[] reported;

            private enum Mode
            {
                Set = 0,
                ToggleClear = 1,
                SetClear = 2,
                Toggle = 3,
                Clear = 4,
                ToggleSet = 5,
                ClearSet = 6,
            }
        }

        private enum Registers : long
        {
            Command = 0x00,
            Config = 0x04,
            Threshold = 0x08,
            ChannelThreshold = 0x0C,
            ChannelLut = 0x1C,
            Counter = 0x2C,
            EventConfig = 0x100,
            ClockEnable = 0x104,
            Prefd = 0x140,
        }
    }
}
