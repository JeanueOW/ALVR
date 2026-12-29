use super::{
    MultiplexedSocketReader, MultiplexedSocketWriter, ReconstructedPacket,
    SHARD_COMMON_PREFIX_SIZE, ShardPrefix, SocketConnectionConfig, StreamRecvQueues,
};
use crate::LOCAL_IP;
use alvr_common::{ConResult, HandleTryAgain, anyhow::Result};
use socket2::{MaybeUninitSlice, SockRef, Socket};
use std::ffi::c_int;
use std::{
    cmp::Ordering,
    collections::HashMap,
    mem::MaybeUninit,
    net::{IpAddr, UdpSocket},
    ptr,
    sync::Arc,
    time::{Duration, Instant},
};

const PROBE_PACKET: &[u8] = b"ALVR_PRB";
const PROBE_ACK_PACKET: &[u8] = b"ALVR_ACK";
const PROBE_SEND_INTERVAL: Duration = Duration::from_millis(50);
const PROBE_ANSWER_INTERVAL: Duration = Duration::from_millis(250);

pub const SHARD_PREFIX_SIZE: usize = SHARD_COMMON_PREFIX_SIZE;

fn socket_peek(socket: &Socket, buffer: &mut [u8]) -> ConResult<usize> {
    #[cfg(windows)]
    const FLAGS: c_int = 0x02 | 0x8000; // MSG_PEEK | MSG_PARTIAL
    #[cfg(not(windows))]
    const FLAGS: c_int = 0x02 | 0x20; // MSG_PEEK | MSG_TRUNC

    let buffer =
        MaybeUninitSlice::new(unsafe { &mut *(ptr::from_mut(buffer) as *mut [MaybeUninit<u8>]) });
    // NB: Using the non vectored call doesn't seem to work
    Ok(socket
        .recv_vectored_with_flags(&mut [buffer], FLAGS)
        .handle_try_again()?
        .0)
}

pub fn bind(local_port: u16, peer_ip: IpAddr, peer_port: u16) -> Result<UdpSocket> {
    let socket = UdpSocket::bind((LOCAL_IP, local_port))?;
    socket.connect((peer_ip, peer_port))?;

    Ok(socket)
}

pub fn probe_peer(socket: &UdpSocket, timeout: Duration) -> Result<bool> {
    socket.set_read_timeout(Some(PROBE_SEND_INTERVAL))?;

    let deadline = Instant::now() + timeout;
    let mut next_probe_instant = Instant::now();
    let mut buffer = [0; SHARD_PREFIX_SIZE];
    while Instant::now() < deadline {
        if Instant::now() >= next_probe_instant {
            socket.send(PROBE_PACKET).ok();
            next_probe_instant = Instant::now() + PROBE_SEND_INTERVAL;
        }

        if let Ok(size) = socket.recv(&mut buffer)
            && &buffer[..size] == PROBE_ACK_PACKET
        {
            return Ok(true);
        }
    }

    Ok(false)
}

pub fn answer_probes(socket: &UdpSocket, timeout: Duration) -> Result<()> {
    socket.set_read_timeout(Some(PROBE_SEND_INTERVAL))?;

    let peek_socket = SockRef::from(socket);
    let mut deadline = Instant::now() + timeout;
    let mut buffer = [0; SHARD_PREFIX_SIZE];
    while Instant::now() < deadline {
        let Ok(size) = socket_peek(&peek_socket, &mut buffer) else {
            continue;
        };

        if buffer.get(..size) != Some(PROBE_PACKET) {
            break;
        }

        socket.recv(&mut buffer).ok();
        socket.send(PROBE_ACK_PACKET).ok();

        deadline = deadline.min(Instant::now() + PROBE_ANSWER_INTERVAL);
    }

    Ok(())
}

pub struct MultiplexedUdpWriter {
    inner: Arc<Socket>,
    max_packet_size: usize,
}

impl MultiplexedSocketWriter for MultiplexedUdpWriter {
    fn payload_offset(&self) -> usize {
        SHARD_PREFIX_SIZE
    }

    fn send(&self, stream_id: u16, packet_index: u32, buffer: &mut Vec<u8>) -> Result<()> {
        super::send_sharded(
            buffer,
            SHARD_PREFIX_SIZE,
            self.max_packet_size,
            stream_id,
            packet_index,
            |shard| {
                self.inner.send(shard)?;

                Ok(())
            },
        )
    }
}

// Maximum accepted reconstructed packet payload (64 MiB) to protect against corrupted shard headers.
const MAX_RECONSTRUCTED_PACKET_BYTES: usize = 64 * 1024 * 1024;
const MAX_POOLED_BITSETS: usize = 32;

struct ShardBitset {
    words: Vec<u64>,
    count: usize,
}

impl ShardBitset {
    fn reset(&mut self, shards_count: usize) {
        let needed = shards_count.div_ceil(64);
        self.words.clear();
        self.words.resize(needed, 0);
        self.count = 0;
    }

    fn insert(&mut self, shard_index: usize) -> bool {
        let word = &mut self.words[shard_index >> 6];
        let mask = 1u64 << (shard_index & 63);
        if (*word & mask) != 0 {
            return false;
        }
        *word |= mask;
        self.count += 1;
        true
    }
}

struct InProgressPacket {
    buffer: Vec<u8>,
    buffer_size: usize,
    shards_count: usize,
    received_shards: ShardBitset,
}

pub struct MultiplexedUdpReader {
    inner: Arc<Socket>,
    max_packet_size: usize,
    recv_buf: Vec<u8>,
    bitset_pool: Vec<Vec<u64>>,
    in_progress_packets: HashMap<u16, HashMap<u32, InProgressPacket>>,
}

impl MultiplexedSocketReader for MultiplexedUdpReader {
    fn payload_offset(&self) -> usize {
        0
    }

    fn recv(&mut self, stream_queues: &HashMap<u16, StreamRecvQueues>) -> ConResult {
        let max_shard_data_size = self.max_packet_size - SHARD_PREFIX_SIZE;

        // Read the full UDP datagram in a single syscall instead of MSG_PEEK + recv.
        let recv_slice = unsafe {
            std::slice::from_raw_parts_mut(
                self.recv_buf.as_mut_ptr().cast::<MaybeUninit<u8>>(),
                self.recv_buf.len(),
            )
        };
        let received_size = self.inner.recv(recv_slice).handle_try_again()?;
        if received_size < SHARD_PREFIX_SIZE {
            return alvr_common::try_again();
        }

        let ShardPrefix {
            stream_id,
            packet_index,
            shards_count: maybe_shards_count,
            shard_index,
        } = ShardPrefix::read(&self.recv_buf[..SHARD_PREFIX_SIZE]);
        let shard_data_len = received_size - SHARD_PREFIX_SIZE;

        if maybe_shards_count == 0
            || shard_index >= maybe_shards_count
            || shard_data_len > max_shard_data_size
            || (shard_index + 1 < maybe_shards_count && shard_data_len != max_shard_data_size)
        {
            return alvr_common::try_again();
        }

        let Some(max_payload_bytes) = max_shard_data_size
            .checked_mul(maybe_shards_count)
            .filter(|&bytes| bytes <= MAX_RECONSTRUCTED_PACKET_BYTES)
        else {
            return alvr_common::try_again();
        };

        let Some(queues) = stream_queues.get(&stream_id) else {
            return alvr_common::try_again();
        };
        let in_progress_packets = self.in_progress_packets.entry(stream_id).or_default();

        if !in_progress_packets.contains_key(&packet_index) {
            let recycled = if let Ok(buffer) = queues.used_buffer_receiver.try_recv() {
                Some(buffer)
            } else if let Some(oldest_idx) = in_progress_packets
                .keys()
                .copied()
                .min_by(|a, b| super::wrapping_cmp(*a, *b))
            {
                // Recycle the oldest in-progress packet first, since it is most likely dead due to
                // a lost shard, preserving newer in-flight packets.
                let old = in_progress_packets.remove(&oldest_idx).unwrap();
                if self.bitset_pool.len() < MAX_POOLED_BITSETS {
                    self.bitset_pool.push(old.received_shards.words);
                }
                Some(old.buffer)
            } else {
                None
            };

            let Some(mut buffer) = recycled else {
                // This branch may be hit in case the thread related to the stream hangs for some reason
                return alvr_common::try_again();
            };

            buffer.clear();
            buffer.reserve(max_payload_bytes);

            let mut received_shards = ShardBitset {
                words: self.bitset_pool.pop().unwrap_or_default(),
                count: 0,
            };
            received_shards.reset(maybe_shards_count);

            in_progress_packets.insert(
                packet_index,
                InProgressPacket {
                    buffer,
                    buffer_size: 0,
                    shards_count: maybe_shards_count,
                    received_shards,
                },
            );
        }

        let in_progress_packet = in_progress_packets.get_mut(&packet_index).unwrap();
        if shard_index >= in_progress_packet.shards_count
            || (shard_index + 1 < in_progress_packet.shards_count
                && shard_data_len != max_shard_data_size)
            || !in_progress_packet.received_shards.insert(shard_index)
        {
            return alvr_common::try_again();
        }

        let packet_start_index = shard_index * max_shard_data_size;
        unsafe {
            ptr::copy_nonoverlapping(
                self.recv_buf.as_ptr().add(SHARD_PREFIX_SIZE),
                in_progress_packet
                    .buffer
                    .as_mut_ptr()
                    .add(packet_start_index),
                shard_data_len,
            );
        }

        in_progress_packet.buffer_size = usize::max(
            in_progress_packet.buffer_size,
            packet_start_index + shard_data_len,
        );

        // Check if packet is complete and send
        if in_progress_packet.received_shards.count == in_progress_packet.shards_count {
            if let Some(mut packet) = in_progress_packets.remove(&packet_index) {
                // Every shard in 0..shards_count has been written contiguously up to buffer_size.
                unsafe { packet.buffer.set_len(packet.buffer_size) };
                if self.bitset_pool.len() < MAX_POOLED_BITSETS {
                    self.bitset_pool.push(packet.received_shards.words);
                }

                queues
                    .packet_queue
                    .send(ReconstructedPacket {
                        index: packet_index,
                        buffer: packet.buffer,
                    })
                    .ok();
            }

            // Discard older in-progress packets
            while let Some(idx) = in_progress_packets
                .keys()
                .copied()
                .find(|idx| super::wrapping_cmp(*idx, packet_index) == Ordering::Less)
            {
                let packet = in_progress_packets.remove(&idx).unwrap();
                if self.bitset_pool.len() < MAX_POOLED_BITSETS {
                    self.bitset_pool.push(packet.received_shards.words);
                }

                // Recycle buffer
                queues.used_buffer_sender.send(packet.buffer).ok();
            }
        }

        Ok(())
    }
}

pub fn split_multiplexed(
    socket: UdpSocket,
    config: &SocketConnectionConfig,
) -> Result<(MultiplexedUdpWriter, MultiplexedUdpReader)> {
    let socket = Arc::new(Socket::from(socket));
    crate::configure_socket(&socket, config)?;

    let writer = MultiplexedUdpWriter {
        inner: Arc::clone(&socket),
        max_packet_size: config.max_packet_size,
    };

    let reader = MultiplexedUdpReader {
        inner: socket,
        max_packet_size: config.max_packet_size,
        recv_buf: vec![0; config.max_packet_size.max(SHARD_PREFIX_SIZE)],
        bitset_pool: Vec::new(),
        in_progress_packets: HashMap::new(),
    };

    Ok((writer, reader))
}

#[cfg(test)]
mod tests {
    use super::*;
    use alvr_session::{SocketBufferConfig, SocketBufferSize};
    use std::net::Ipv4Addr;
    use std::sync::mpsc;

    fn test_config(max_packet_size: usize) -> SocketConnectionConfig {
        SocketConnectionConfig {
            timeout: Duration::from_millis(200),
            buffer_config: SocketBufferConfig {
                send_size_bytes: SocketBufferSize::Default,
                recv_size_bytes: SocketBufferSize::Default,
            },
            max_packet_size,
            dscp: None,
        }
    }

    struct UdpTestPair {
        writer: MultiplexedUdpWriter,
        reader: MultiplexedUdpReader,
        queues: HashMap<u16, StreamRecvQueues>,
        pkt_rx: mpsc::Receiver<ReconstructedPacket>,
        buf_tx: mpsc::Sender<Vec<u8>>,
    }

    fn make_pair(max_packet_size: usize, buffers: usize) -> UdpTestPair {
        let s1 = UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).unwrap();
        let s2 = UdpSocket::bind((Ipv4Addr::LOCALHOST, 0)).unwrap();
        s1.connect(s2.local_addr().unwrap()).unwrap();
        s2.connect(s1.local_addr().unwrap()).unwrap();

        let cfg = test_config(max_packet_size);
        let (writer, _) = split_multiplexed(s1, &cfg).unwrap();
        let (_, reader) = split_multiplexed(s2, &cfg).unwrap();

        let (pkt_tx, pkt_rx) = mpsc::channel();
        let (buf_tx, buf_rx) = mpsc::channel();
        for _ in 0..buffers {
            buf_tx.send(Vec::new()).unwrap();
        }
        let mut queues = HashMap::new();
        queues.insert(
            1,
            StreamRecvQueues {
                used_buffer_sender: buf_tx.clone(),
                used_buffer_receiver: buf_rx,
                packet_queue: pkt_tx,
            },
        );
        UdpTestPair {
            writer,
            reader,
            queues,
            pkt_rx,
            buf_tx,
        }
    }

    #[test]
    fn reassembles_multishard_and_out_of_order_packets() {
        let UdpTestPair {
            writer,
            mut reader,
            queues,
            pkt_rx,
            buf_tx,
        } = make_pair(64, 4);
        let payload: Vec<u8> = (0..320u32).map(|i| (i * 13 % 251) as u8).collect();
        let mut send_buf = vec![0u8; SHARD_PREFIX_SIZE];
        send_buf.extend_from_slice(&payload);
        writer.send(1, 0, &mut send_buf).unwrap();

        while pkt_rx.try_recv().is_err() {
            assert!(reader.recv(&queues).is_ok());
        }
        // Re-test with fresh send and verify exact bytes.
        let mut send_buf = vec![0u8; SHARD_PREFIX_SIZE];
        send_buf.extend_from_slice(&payload);
        writer.send(1, 1, &mut send_buf).unwrap();
        let pkt = loop {
            assert!(reader.recv(&queues).is_ok());
            if let Ok(p) = pkt_rx.try_recv() {
                break p;
            }
        };
        assert_eq!(pkt.index, 1);
        assert_eq!(pkt.buffer, payload);
        buf_tx.send(pkt.buffer).unwrap();

        // Out-of-order shards + duplicate shard for packet 2
        let max_data = 64 - SHARD_PREFIX_SIZE;
        let shards = payload.len().div_ceil(max_data);
        for &idx in &[shards - 1, 0, 2, 0, 1, 3, 4, 5, 6] {
            if idx >= shards {
                continue;
            }
            let start = idx * max_data;
            let end = (start + max_data).min(payload.len());
            let mut datagram = vec![0u8; SHARD_PREFIX_SIZE + (end - start)];
            ShardPrefix {
                stream_id: 1,
                packet_index: 2,
                shards_count: shards,
                shard_index: idx,
            }
            .write(&mut datagram);
            datagram[SHARD_PREFIX_SIZE..].copy_from_slice(&payload[start..end]);
            writer.inner.send(&datagram).unwrap();
        }
        let pkt2 = loop {
            let _ = reader.recv(&queues);
            if let Ok(p) = pkt_rx.try_recv() {
                break p;
            }
        };
        assert_eq!(pkt2.index, 2);
        assert_eq!(pkt2.buffer, payload);
    }

    #[test]
    fn evicts_oldest_incomplete_packet_when_pool_exhausted() {
        let UdpTestPair {
            writer,
            mut reader,
            queues,
            pkt_rx,
            ..
        } = make_pair(64, 2);
        // Send incomplete shard 0 for packets 10 and 11 (fills both buffers)
        for pkt_idx in [10u32, 11u32] {
            let mut d = vec![0u8; 64];
            ShardPrefix {
                stream_id: 1,
                packet_index: pkt_idx,
                shards_count: 2,
                shard_index: 0,
            }
            .write(&mut d);
            writer.inner.send(&d).unwrap();
            assert!(reader.recv(&queues).is_ok());
        }
        // Packet 12 (complete 1-shard) should evict oldest (10), not 11, and then discard 11 too.
        let mut d = vec![0u8; SHARD_PREFIX_SIZE + 5];
        ShardPrefix {
            stream_id: 1,
            packet_index: 12,
            shards_count: 1,
            shard_index: 0,
        }
        .write(&mut d);
        d[SHARD_PREFIX_SIZE..].copy_from_slice(b"hello");
        writer.inner.send(&d).unwrap();
        assert!(reader.recv(&queues).is_ok());
        let pkt = pkt_rx.try_recv().unwrap();
        assert_eq!(pkt.index, 12);
        assert_eq!(&pkt.buffer, b"hello");
        assert!(reader.in_progress_packets.get(&1).unwrap().is_empty());
    }
}
