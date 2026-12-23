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

namespace Antmicro.Renode.Peripherals.SPI
{
    // An SPI master of the uDMA of the bao1x. The uDMA feeds it 32-bit commands from one
    // channel, and moves the words that the commands send and receive through two more.
    // A device registered at 0 to 3 is on that chip select of the controller. A device
    // registered at 4 + n has its chip select, which is active low, on input n of the
    // model, for a pin of the GPIO.
    //
    // A command takes the time that its bits take at the clock that the last CFG command
    // set, and the events of the channels that it ran to their ends follow at its end. A
    // word goes to a device in whole bytes, the highest first, or the lowest first for a
    // command that sends the least significant bit first. Four data lines only shorten
    // the time of a command. A wait for an event of the uDMA ends at once. With no chip
    // select low, words go nowhere and ones come back.
    public class Bao1xSpim : SimpleContainer<ISPIPeripheral>, IDoubleWordPeripheral,
        IProvidesRegisterCollection<DoubleWordRegisterCollection>, IKnownSize, IGPIOReceiver
    {
        public Bao1xSpim(IMachine machine, long frequency = 99800000) : base(machine)
        {
            this.frequency = frequency;
            sysbus = machine.GetSystemBus(this);
            RegistersCollection = new DoubleWordRegisterCollection(this);
            RxIRQ = new GPIO();
            TxIRQ = new GPIO();
            CmdIRQ = new GPIO();
            EotIRQ = new GPIO();
            rx = new Channel(RxIRQ);
            tx = new Channel(TxIRQ);
            cmd = new Channel(CmdIRQ);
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

        public void OnGPIO(int number, bool value)
        {
            if(number < 0 || number >= ExternalChipSelectCount)
            {
                return;
            }

            lock(locker)
            {
                var bit = 1u << (ChipSelectCount + number);

                if(!value)
                {
                    chipSelects |= bit;
                }
                else if((chipSelects & bit) != 0)
                {
                    foreach(var device in Selected(bit))
                    {
                        device.FinishTransmission();
                    }
                    chipSelects &= ~bit;
                }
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
                clockDivider = 0;
                chipSelects = 0;
                quad = false;
                status = Status.None;
                checkMatched = false;
                capturing = false;
                replaying = false;
                replay.Clear();
            }
        }

        public DoubleWordRegisterCollection RegistersCollection { get; }

        public GPIO RxIRQ { get; }

        public GPIO TxIRQ { get; }

        public GPIO CmdIRQ { get; }

        public GPIO EotIRQ { get; }

        public long Size => 0x1000;

        private void DefineRegisters()
        {
            DefineChannel(Registers.RxAddress, rx, "RX", true, true);
            DefineChannel(Registers.TxAddress, tx, "TX", true, false);
            DefineChannel(Registers.CommandAddress, cmd, "CMD", false, false);

            Registers.Status.Define(this)
                .WithValueField(0, 2, FieldMode.Read, valueProviderCallback: _ => (ulong)status, name: "STATUS")
                .WithReservedBits(2, 30);
        }

        // The address, the size and the configuration of a channel. The command channel
        // moves words of 32 bits only. The size of the items of the transmit channel can
        // be written, and reads as zero.
        private void DefineChannel(Registers address, Channel channel, string name, bool hasDataSize, bool isRx)
        {
            ((Registers)((long)address + 0x0)).Define(this)
                .WithValueField(0, 32, valueProviderCallback: _ => channel.Address,
                    writeCallback: (_, value) => channel.StartAddress = (uint)value, name: name + "_SADDR");

            ((Registers)((long)address + 0x4)).Define(this)
                .WithValueField(0, 20, valueProviderCallback: _ => channel.Left,
                    writeCallback: (_, value) => channel.StartSize = (uint)value, name: name + "_SIZE")
                .WithReservedBits(20, 12);

            var configuration = ((Registers)((long)address + 0x8)).Define(this)
                .WithFlag(0, valueProviderCallback: _ => channel.Continuous,
                    writeCallback: (_, value) => channel.Continuous = value, name: "CONTINUOUS")
                .WithValueField(1, 2, valueProviderCallback: _ => isRx ? channel.DataSize : (hasDataSize ? 0u : 2u),
                    writeCallback: (_, value) =>
                    {
                        if(hasDataSize)
                        {
                            channel.DataSize = (uint)value;
                        }
                    }, name: "DATASIZE")
                .WithReservedBits(3, 1)
                .WithFlag(4, valueProviderCallback: _ => channel.Enabled, name: "EN")
                .WithFlag(5, FieldMode.Read, valueProviderCallback: _ => channel.Pending, name: "PENDING")
                .WithFlag(6, FieldMode.Write, name: "CLR");

            if(isRx)
            {
                configuration
                    .WithFlag(7, name: "BACKPRESSURE")
                    .WithReservedBits(8, 24);
            }
            else
            {
                configuration.WithReservedBits(7, 25);
            }

            configuration.WithWriteCallback((_, value) =>
            {
                if((value & (1u << 4)) != 0)
                {
                    channel.Enable();
                }
                else if((value & (1u << 6)) != 0)
                {
                    channel.Clear();
                }
                Run();
            });
        }

        // Run commands until one takes time, or waits for a channel.
        private void Run()
        {
            while(!scheduled)
            {
                var progress = operation == Operation.None ? NextCommand() : Transfer();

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
            var period = clockDivider == 0 ? 1 : 2 * clockDivider;
            var delay = (ulong)(cycles * (ulong)period * 1e9 / frequency);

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
            }, "bao1x spim");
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

        private bool NextCommand()
        {
            uint word;
            var first = false;

            if(replaying)
            {
                var entry = replay.Dequeue();
                replay.Enqueue(entry);
                word = entry.Key;
                first = entry.Value;
            }
            else if(!cmd.TryTake(sysbus, out word, out var _))
            {
                return false;
            }

            if(capturing)
            {
                // The commands of a loop are kept, and not run, until the loop ends
                if((Command)(word >> 28) == Command.RepeatEnd)
                {
                    capturing = false;
                    replaying = replay.Count > 0;
                }
                else if(replay.Count < ReplayDepth)
                {
                    replay.Enqueue(new KeyValuePair<uint, bool>(word, replay.Count == 0));
                }
                else
                {
                    this.Log(LogLevel.Warning, "Command 0x{0:X8} does not fit in the loop of {1} commands", word, ReplayDepth);
                }
                return true;
            }

            if(replaying)
            {
                // The loop ends at its first command, which runs once more
                if((first && repeats == 0) || checkMatched)
                {
                    status = checkMatched ? Status.CheckMatched : Status.EndOfLoop;
                    checkMatched = false;
                    replaying = false;
                }
                else if(first)
                {
                    repeats--;
                }
            }

            Execute(word);
            return true;
        }

        private void Execute(uint word)
        {
            var command = (Command)(word >> 28);

            words = (word & 0xFFFF) + 1;
            bits = ((word >> 16) & 0x1F) + 1;
            lsbFirst = (word & (1u << 26)) != 0;
            switch((word >> 21) & 0x3)
            {
            case 1:
                wordsPerItem = 2;
                slot = 16;
                break;
            case 2:
                wordsPerItem = 4;
                slot = 8;
                break;
            default:
                wordsPerItem = 1;
                slot = 0;
                break;
            }

            switch(command)
            {
            case Command.Configure:
                clockPolarity = (word & (1u << 9)) != 0;
                clockPhase = (word & (1u << 8)) != 0;
                clockDivider = (int)(word & 0xFF);
                this.Log(LogLevel.Debug, "CPOL {0}, CPHA {1}, clock divider {2}", clockPolarity, clockPhase, clockDivider);
                cycles += 2;
                break;

            case Command.StartOfTransfer:
                chipSelects |= 1u << (int)(word & 0x3);
                cycles += (word & 0xFF) + 1;
                break;

            case Command.SendCommand:
                quad = (word & (1u << 27)) != 0;
                Exchange(word & 0xFFFF, (int)bits, false);
                cycles += Cycles(bits);
                break;

            case Command.Dummy:
                quad = (word & (1u << 27)) != 0;
                Exchange(0, (int)bits, false);
                cycles += Cycles(bits);
                break;

            case Command.Wait:
                switch((word >> 8) & 0x3)
                {
                case 0:
                    this.Log(LogLevel.Warning, "Event {0} of the uDMA is not modelled: not waiting for it", word & 0x3);
                    break;
                case 1:
                    cycles += (word & 0xFF) + 1;
                    break;
                default:
                    break;
                }
                break;

            case Command.TransmitData:
                quad = (word & (1u << 27)) != 0;
                operation = Operation.Transmit;
                break;

            case Command.ReceiveData:
                quad = (word & (1u << 27)) != 0;
                operation = Operation.Receive;
                break;

            case Command.FullDuplex:
                quad = false;
                operation = Operation.FullDuplex;
                break;

            case Command.ReceiveCheck:
            {
                quad = (word & (1u << 27)) != 0;
                bits = ((word >> 16) & 0xF) + 1;

                var expected = word & 0xFFFF;
                var received = Exchange(0, (int)bits, lsbFirst) & 0xFFFF;

                switch((word >> 24) & 0x3)
                {
                case 0:
                    checkMatched = received == expected;
                    break;
                case 1:
                    checkMatched = (received & expected) == expected;
                    break;
                case 2:
                    checkMatched = (~received & ~expected & 0xFFFF) == (~expected & 0xFFFF);
                    break;
                default:
                    checkMatched = (received & expected) != expected;
                    break;
                }
                cycles += Cycles(bits);
                break;
            }

            case Command.Repeat:
                repeats = word & 0xFFFF;
                replay.Clear();
                capturing = true;
                status = Status.None;
                break;

            case Command.EndOfTransfer:
                if((word & (1u << 1)) == 0)
                {
                    foreach(var device in Selected(OwnChipSelects))
                    {
                        device.FinishTransmission();
                    }
                    chipSelects &= ~OwnChipSelects;
                    cycles += 1;
                }
                if((word & (1u << 0)) != 0)
                {
                    events.Add(EotIRQ);
                }
                break;

            case Command.SetupAddress:
                ((word & (1u << 27)) != 0 ? tx : rx).StartAddress = word;
                break;

            case Command.SetupSize:
            {
                var channel = (word & (1u << 27)) != 0 ? tx : rx;

                channel.StartSize = word & 0xFFFFF;
                channel.DataSize = (word >> 25) & 0x3;
                channel.Enable();
                break;
            }

            default:
                // The controller takes these and does nothing
                this.Log(LogLevel.Warning, "Command 0x{0:X8} does nothing", word);
                break;
            }
        }

        // Move the words of a command through the channels, for as long as they have items.
        // Returns false while the command waits for a channel.
        private bool Transfer()
        {
            var transmit = operation != Operation.Receive;
            var receive = operation != Operation.Transmit;
            var mask = bits == 32 ? uint.MaxValue : (1u << (int)bits) - 1;

            while(words > 0)
            {
                var count = Math.Min(words, wordsPerItem);
                var output = 0u;
                var input = 0u;

                if((transmit && !tx.Enabled) || (receive && !rx.Enabled))
                {
                    return false;
                }

                if(transmit)
                {
                    tx.TryTake(sysbus, out output, out var _);
                }

                for(var i = 0; i < count; i++)
                {
                    var received = Exchange(transmit ? (output >> (i * slot)) & mask : 0, (int)bits, lsbFirst);

                    input |= (received & mask) << (i * slot);
                }

                if(receive)
                {
                    rx.TryPut(sysbus, input);
                }

                words -= count;
                cycles += count * Cycles(bits);
            }

            operation = Operation.None;
            return true;
        }

        // Send a word to the devices whose chip selects are low, and return what they answer.
        private uint Exchange(uint value, int length, bool lowestFirst)
        {
            var bytes = (length + 7) / 8;
            var result = 0u;
            var any = false;

            if(length % 8 != 0)
            {
                this.Log(LogLevel.Debug, "A word of {0} bits goes to the device as {1} bytes", length, bytes);
            }

            for(var i = 0; i < bytes; i++)
            {
                var shift = 8 * (lowestFirst ? i : bytes - 1 - i);
                var answer = (byte)0xFF;

                foreach(var device in Selected(uint.MaxValue))
                {
                    answer = device.Transmit((byte)(value >> shift));
                    any = true;
                }
                result |= (uint)answer << shift;
            }

            if(!any)
            {
                this.Log(LogLevel.Debug, "No device with its chip select low takes 0x{0:X}", value);
            }
            return result;
        }

        private IEnumerable<ISPIPeripheral> Selected(uint mask)
        {
            for(var i = 0; i < ChipSelectCount + ExternalChipSelectCount; i++)
            {
                if((chipSelects & mask & (1u << i)) != 0 && TryGetByAddress(i, out var device))
                {
                    yield return device;
                }
            }
        }

        private uint Cycles(uint length)
        {
            return quad ? (length + 3) / 4 : length;
        }

        private readonly long frequency;
        private readonly IBusController sysbus;
        private readonly Channel rx;
        private readonly Channel tx;
        private readonly Channel cmd;
        private readonly object locker = new object();
        private readonly List<GPIO> events = new List<GPIO>();
        private readonly Queue<KeyValuePair<uint, bool>> replay = new Queue<KeyValuePair<uint, bool>>();

        private int generation;
        private bool scheduled;
        private ulong cycles;
        private Operation operation;
        private uint words;
        private uint bits;
        private uint wordsPerItem;
        private int slot;
        private bool lsbFirst;
        private bool quad;
        private bool clockPolarity;
        private bool clockPhase;
        private int clockDivider;
        private uint chipSelects;
        private Status status;
        private bool checkMatched;
        private bool capturing;
        private bool replaying;
        private uint repeats;

        private const int ChipSelectCount = 4;
        private const int ExternalChipSelectCount = 28;
        private const uint OwnChipSelects = 0xF;
        private const int ReplayDepth = 6;

        // A channel of the uDMA: it moves items of one, two or four bytes between a buffer
        // and its peripheral, and raises its event at the end of the buffer. A channel that
        // is enabled while it runs starts again at the end of its buffer, with the address
        // and the size that its registers hold then.
        private class Channel
        {
            public Channel(GPIO channelEvent)
            {
                Event = channelEvent;
            }

            public void Reset()
            {
                StartAddress = 0;
                StartSize = 0;
                Continuous = false;
                DataSize = 2;
                Clear();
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

            public void Clear()
            {
                Address = 0;
                Left = 0;
                Enabled = false;
                Pending = false;
                finished = false;
            }

            public bool TryTake(IBusController bus, out uint value, out uint count)
            {
                value = 0;
                count = 0;
                if(!Enabled)
                {
                    return false;
                }

                count = Math.Max(1, Math.Min(Step, Left));
                for(var i = 0u; i < count; i++)
                {
                    value |= (uint)bus.ReadByte(Address + i) << (int)(8 * i);
                }
                Advance();
                return true;
            }

            public bool TryPut(IBusController bus, uint value)
            {
                if(!Enabled)
                {
                    return false;
                }

                var count = Math.Max(1, Math.Min(Step, Left));

                for(var i = 0u; i < count; i++)
                {
                    bus.WriteByte(Address + i, (byte)(value >> (int)(8 * i)));
                }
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

            public uint DataSize { get; set; }

            public uint Address { get; private set; }

            public uint Left { get; private set; }

            public bool Enabled { get; private set; }

            public bool Pending { get; private set; }

            // A data size of three does not advance on the chip, which never ends
            private uint Step => DataSize == 3 ? 1 : 1u << (int)DataSize;

            private void Advance()
            {
                if(Left > Step)
                {
                    Left -= Step;
                    Address += Step;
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

            private bool finished;
        }

        private enum Operation
        {
            None,
            Transmit,
            Receive,
            FullDuplex,
        }

        private enum Status
        {
            None = 0,
            CheckMatched = 1,
            EndOfLoop = 2,
        }

        private enum Command
        {
            Configure = 0x0,
            StartOfTransfer = 0x1,
            SendCommand = 0x2,
            Dummy = 0x4,
            Wait = 0x5,
            TransmitData = 0x6,
            ReceiveData = 0x7,
            Repeat = 0x8,
            EndOfTransfer = 0x9,
            RepeatEnd = 0xA,
            ReceiveCheck = 0xB,
            FullDuplex = 0xC,
            SetupAddress = 0xD,
            SetupSize = 0xE,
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
        }
    }
}
