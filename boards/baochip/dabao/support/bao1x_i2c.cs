//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using System;
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.I2C
{
    // An I2C master of the uDMA of the bao1x. The uDMA feeds it 32-bit commands from one
    // channel, the bytes that the WR command sends from a second, and stores the bytes
    // that it reads through a third.
    //
    // A command takes the time that its bits take at the divider that the last CFG command
    // set, and the events of the channels that it ran to their ends follow at its end. A
    // device gets the bytes written to it at the next start or stop, and is read once for
    // all the bytes up to the one that is not acknowledged, or up to the next start, stop
    // or EOT command. A device that exists acknowledges every byte, and no device does
    // for an address without one. Arbitration is never lost, and a wait for an event of
    // the uDMA ends at once.
    public class Bao1xI2c : SimpleContainer<II2CPeripheral>, IDoubleWordPeripheral,
        IProvidesRegisterCollection<DoubleWordRegisterCollection>, IKnownSize
    {
        public Bao1xI2c(IMachine machine, long frequency = 99800000) : base(machine)
        {
            this.frequency = frequency;
            sysbus = machine.GetSystemBus(this);
            RegistersCollection = new DoubleWordRegisterCollection(this);
            RxIRQ = new GPIO();
            TxIRQ = new GPIO();
            CmdIRQ = new GPIO();
            EotIRQ = new GPIO();
            NackIRQ = new GPIO();
            ErrIRQ = new GPIO();
            rx = new Channel(RxIRQ, 1);
            tx = new Channel(TxIRQ, 1);
            cmd = new Channel(CmdIRQ, 4);
            DefineRegisters();
            Reset();
        }

        public uint ReadDoubleWord(long offset)
        {
            lock(locker)
            {
                return RegistersCollection.Read(offset);
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            lock(locker)
            {
                RegistersCollection.Write(offset, value);
            }
        }

        public override void Reset()
        {
            lock(locker)
            {
                RegistersCollection.Reset();
                rx.Reset();
                tx.Reset();
                cmd.Reset();
                generation++;
                scheduled = false;
                events.Clear();
                cycles = 0;
                operation = Operation.None;
                count = 0;
                repeats = 0;
                skip = false;
                divider = DefaultDivider;
                busy = false;
                nack = false;
                expectAddress = false;
                selected = null;
                reading = false;
                pendingRead = 0;
                written.Clear();
                received.Clear();
            }
        }

        public DoubleWordRegisterCollection RegistersCollection { get; }

        public GPIO RxIRQ { get; }

        public GPIO TxIRQ { get; }

        public GPIO CmdIRQ { get; }

        public GPIO EotIRQ { get; }

        public GPIO NackIRQ { get; }

        public GPIO ErrIRQ { get; }

        public long Size => 0x1000;

        private void DefineRegisters()
        {
            DefineChannel(Registers.RxAddress, rx, "RX", false);
            DefineChannel(Registers.TxAddress, tx, "TX", false);
            DefineChannel(Registers.CommandAddress, cmd, "CMD", true);

            Registers.Status.Define(this)
                .WithFlag(0, FieldMode.Read, valueProviderCallback: _ =>
                    busy || rx.Left != 0 || tx.Left != 0 || cmd.Left != 0, name: "BUSY")
                .WithFlag(1, FieldMode.Read, valueProviderCallback: _ => false, name: "ARB_LOST")
                .WithReservedBits(2, 30);

            // The chip has nothing behind this register
            Registers.Setup.Define(this)
                .WithTaggedFlag("DO_RST", 0)
                .WithReservedBits(1, 31);

            Registers.Ack.Define(this)
                .WithFlag(0, FieldMode.Read, valueProviderCallback: _ =>
                {
                    var result = nack;

                    nack = false;
                    return result;
                }, name: "NACK")
                .WithReservedBits(1, 31);
        }

        // The address, the size and the configuration of a channel. A channel has no bit
        // that stops it.
        private void DefineChannel(Registers address, Channel channel, string name, bool isCommand)
        {
            ((Registers)((long)address + 0x0)).Define(this)
                .WithValueField(0, 32, valueProviderCallback: _ => channel.Address,
                    writeCallback: (_, value) => channel.StartAddress = (uint)value, name: name + "_SADDR");

            ((Registers)((long)address + 0x4)).Define(this)
                .WithValueField(0, 20, valueProviderCallback: _ => channel.Left,
                    writeCallback: (_, value) => channel.StartSize = (uint)value, name: name + "_SIZE")
                .WithReservedBits(20, 12);

            ((Registers)((long)address + 0x8)).Define(this)
                .WithFlag(0, valueProviderCallback: _ => channel.Continuous,
                    writeCallback: (_, value) => channel.Continuous = value, name: "CONTINUOUS")
                .WithValueField(1, 2, FieldMode.Read, valueProviderCallback: _ => isCommand ? 2u : 0u, name: "DATASIZE")
                .WithReservedBits(3, 1)
                .WithFlag(4, valueProviderCallback: _ => channel.Enabled, name: "EN")
                .WithFlag(5, FieldMode.Read, valueProviderCallback: _ => channel.Pending, name: "PENDING")
                .WithReservedBits(6, 26)
                .WithWriteCallback((_, value) =>
                {
                    if((value & (1u << 4)) != 0)
                    {
                        channel.Enable();
                    }
                    Run();
                });
        }

        // Run commands until one takes time, or waits for a channel.
        private void Run()
        {
            while(!scheduled)
            {
                var progress = Step();

                foreach(var channel in new[] { rx, tx, cmd })
                {
                    if(channel.TakeFinished())
                    {
                        events.Add(channel.Event);
                    }
                }

                if(cycles > 0 || !progress)
                {
                    Schedule();
                }

                if(!progress)
                {
                    return;
                }
            }
        }

        // Raise the events of what ran, once it has taken its time, and go on from there.
        private void Schedule()
        {
            var delay = (ulong)(cycles * (ulong)(divider + 1) * 1e9 / frequency);

            cycles = 0;
            if(delay == 0)
            {
                RaiseEvents();
                return;
            }

            var scheduledGeneration = generation;

            scheduled = true;
            machine.ScheduleAction(TimeInterval.FromNanoseconds(delay), _ =>
            {
                lock(locker)
                {
                    if(scheduledGeneration != generation)
                    {
                        return;
                    }
                    scheduled = false;
                    RaiseEvents();
                    Run();
                }
            }, "bao1x i2c");
        }

        private void RaiseEvents()
        {
            var raised = events.ToArray();

            events.Clear();
            foreach(var raisedEvent in raised)
            {
                raisedEvent.Blink();
            }
        }

        // Returns false while there is no command, or while a command waits for a channel.
        private bool Step()
        {
            switch(operation)
            {
            case Operation.Write:
                while(count > 0)
                {
                    if(!tx.TryTake(sysbus, out var value))
                    {
                        return false;
                    }
                    WriteByte((byte)value);
                    count--;
                }
                operation = Operation.None;
                return true;

            case Operation.Store:
                while(received.Count > 0)
                {
                    if(!rx.TryPut(sysbus, received.Peek()))
                    {
                        return false;
                    }
                    received.Dequeue();
                }
                operation = Operation.None;
                return true;

            default:
                break;
            }

            if(!cmd.TryTake(sysbus, out var word))
            {
                return false;
            }

            if(skip)
            {
                skip = false;
                return true;
            }

            Execute(word);
            return true;
        }

        private void Execute(uint word)
        {
            var command = (Command)(word >> 28);
            var times = repeats + 1;

            switch(command)
            {
            case Command.Start:
                FlushRead();
                FlushWrite();
                if(!busy)
                {
                    busy = true;
                    events.Add(ErrIRQ);
                }
                expectAddress = true;
                cycles += BitCycles;
                break;

            case Command.Stop:
                FlushRead();
                FlushWrite();
                selected?.FinishTransmission();
                selected = null;
                busy = false;
                expectAddress = false;
                cycles += BitCycles;
                break;

            case Command.ReadAck:
            case Command.ReadNack:
                repeats = 0;
                pendingRead += times;
                cycles += times * ByteCycles;
                if(command == Command.ReadNack)
                {
                    FlushRead();
                }
                break;

            case Command.Write:
                repeats = 0;
                count = times;
                operation = Operation.Write;
                break;

            case Command.WriteByte:
                // The bytes of a repeated command come from the transmit channel
                WriteByte((byte)word);
                count = repeats;
                repeats = 0;
                if(count > 0)
                {
                    operation = Operation.Write;
                }
                break;

            case Command.Wait:
                cycles += ((word & 0xFF) + 1) * BitCycles;
                break;

            case Command.WaitEvent:
                this.Log(LogLevel.Warning, "Event {0} of the uDMA is not modelled: not waiting for it", (word >> 24) & 0x3);
                break;

            case Command.Repeat:
                // A count whose low byte is zero skips the next command instead
                if((word & 0xFF) == 0)
                {
                    repeats = 0;
                    skip = true;
                }
                else
                {
                    repeats = (word & 0xFFFF) - 1;
                }
                break;

            case Command.Configure:
                divider = word & 0xFFFF;
                break;

            case Command.EndOfTransfer:
                FlushRead();
                events.Add(EotIRQ);
                break;

            case Command.SetupAddress:
            {
                var channel = (word & (1u << 27)) != 0 ? tx : rx;

                channel.StartAddress = (channel.StartAddress & ~AddressMask) | (word & AddressMask);
                break;
            }

            case Command.SetupSize:
            {
                var channel = (word & (1u << 27)) != 0 ? tx : rx;

                channel.StartSize = word & 0xFFFFF;
                channel.Enable();
                break;
            }

            default:
                // The controller takes these and does nothing
                this.Log(LogLevel.Warning, "Command 0x{0:X8} does nothing", word);
                break;
            }
        }

        private void WriteByte(byte value)
        {
            cycles += ByteCycles;

            if(expectAddress)
            {
                expectAddress = false;
                reading = (value & 1) != 0;
                if(!TryGetByAddress(value >> 1, out selected))
                {
                    selected = null;
                    this.Log(LogLevel.Debug, "No device at address 0x{0:X2}", value >> 1);
                }
            }
            else if(selected != null)
            {
                written.Add(value);
            }

            if(selected == null)
            {
                nack = true;
                events.Add(NackIRQ);
            }
        }

        private void FlushWrite()
        {
            if(written.Count > 0)
            {
                this.Log(LogLevel.Debug, "Write {0}", BitConverter.ToString(written.ToArray()));
                selected?.Write(written.ToArray());
                written.Clear();
            }
        }

        private void FlushRead()
        {
            if(pendingRead == 0)
            {
                return;
            }

            var data = (selected != null && reading) ? selected.Read((int)pendingRead) : new byte[0];
            this.Log(LogLevel.Debug, "Read {0} of {1} bytes: {2}", data.Length, pendingRead, BitConverter.ToString(data));

            for(var i = 0; i < pendingRead; i++)
            {
                // Nothing pulls the data line low without a device
                received.Enqueue(i < data.Length ? data[i] : (byte)0xFF);
            }
            pendingRead = 0;
            operation = Operation.Store;
        }

        // A bit takes four periods of the divided clock, and a byte nine bits
        private uint BitCycles => 4;

        private uint ByteCycles => 9 * BitCycles;

        private readonly long frequency;
        private readonly IBusController sysbus;
        private readonly Channel rx;
        private readonly Channel tx;
        private readonly Channel cmd;
        private readonly object locker = new object();
        private readonly List<GPIO> events = new List<GPIO>();
        private readonly List<byte> written = new List<byte>();
        private readonly Queue<byte> received = new Queue<byte>();

        private int generation;
        private bool scheduled;
        private ulong cycles;
        private Operation operation;
        private uint count;
        private uint repeats;
        private bool skip;
        private uint divider;
        private bool busy;
        private bool nack;
        private bool expectAddress;
        private II2CPeripheral selected;
        private bool reading;
        private uint pendingRead;

        private const uint DefaultDivider = 0x100;
        // The commands that set the address of a channel hold its low 21 bits
        private const uint AddressMask = 0x1FFFFF;

        // A channel of the uDMA: it moves bytes, or words for the commands, between a
        // buffer and its peripheral, and raises its event at the end of the buffer. A
        // channel that is enabled while it runs starts again at the end of its buffer,
        // with the address and the size that its registers hold then.
        private class Channel
        {
            public Channel(GPIO channelEvent, uint step)
            {
                Event = channelEvent;
                this.step = step;
            }

            public void Reset()
            {
                StartAddress = 0;
                StartSize = 0;
                Continuous = false;
                Address = 0;
                Left = 0;
                Enabled = false;
                Pending = false;
                finished = false;
            }

            public void Enable()
            {
                if(Enabled)
                {
                    Pending = true;
                    return;
                }
                Address = StartAddress;
                Left = StartSize;
                Enabled = true;
            }

            public bool TryTake(IBusController bus, out uint value)
            {
                value = 0;
                if(!Enabled)
                {
                    return false;
                }

                var count = Math.Max(1, Math.Min(step, Left));

                for(var i = 0u; i < count; i++)
                {
                    value |= (uint)bus.ReadByte(Address + i) << (int)(8 * i);
                }
                Advance();
                return true;
            }

            public bool TryPut(IBusController bus, byte value)
            {
                if(!Enabled)
                {
                    return false;
                }

                bus.WriteByte(Address, value);
                Advance();
                return true;
            }

            public bool TakeFinished()
            {
                var result = finished;

                finished = false;
                return result;
            }

            public GPIO Event { get; }

            public uint StartAddress { get; set; }

            public uint StartSize { get; set; }

            public bool Continuous { get; set; }

            public uint Address { get; private set; }

            public uint Left { get; private set; }

            public bool Enabled { get; private set; }

            public bool Pending { get; private set; }

            private void Advance()
            {
                if(Left > step)
                {
                    Left -= step;
                    Address += step;
                    return;
                }

                finished = true;
                if(Continuous || Pending)
                {
                    Pending = false;
                    Address = StartAddress;
                    Left = StartSize;
                }
                else
                {
                    Address = 0;
                    Left = 0;
                    Enabled = false;
                }
            }

            private readonly uint step;
            private bool finished;
        }

        private enum Operation
        {
            None,
            Write,
            Store,
        }

        private enum Command
        {
            Start = 0x0,
            WaitEvent = 0x1,
            Stop = 0x2,
            SetupAddress = 0x3,
            ReadAck = 0x4,
            SetupSize = 0x5,
            ReadNack = 0x6,
            WriteByte = 0x7,
            Write = 0x8,
            EndOfTransfer = 0x9,
            Wait = 0xA,
            Repeat = 0xC,
            Configure = 0xE,
        }

        private enum Registers
        {
            RxAddress = 0x00,
            RxSize = 0x04,
            RxConfiguration = 0x08,
            TxAddress = 0x10,
            TxSize = 0x14,
            TxConfiguration = 0x18,
            CommandAddress = 0x20,
            CommandSize = 0x24,
            CommandConfiguration = 0x28,
            Status = 0x30,
            Setup = 0x34,
            Ack = 0x38,
        }
    }
}
