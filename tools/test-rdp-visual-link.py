"""Apply latency and a bounded FIFO link rate to a local RDP test."""

import argparse
import collections
import selectors
import socket
import time


def run_link(front, back, one_way_delay, bit_rate):
    queue_limit_seconds = 0.100
    queues = [collections.deque(), collections.deque()]
    available_at = [0.0, 0.0]
    client = None
    with selectors.DefaultSelector() as selector:
        selector.register(front, selectors.EVENT_READ, 0)
        selector.register(back, selectors.EVENT_READ, 1)
        print("Test link ready", flush=True)
        while True:
            now = time.perf_counter()
            next_delivery = []
            for direction, queue in enumerate(queues):
                while queue and queue[0][0] <= now:
                    _, packet = queue.popleft()
                    if direction == 0:
                        back.send(packet)
                    else:
                        front.sendto(packet, client)
                if queue:
                    next_delivery.append(queue[0][0])
            timeout = max(0.0, min(next_delivery) - time.perf_counter()) if next_delivery else None
            for key, _ in selector.select(timeout):
                direction = key.data
                while True:
                    try:
                        packet, peer = key.fileobj.recvfrom(65535)
                    except BlockingIOError:
                        break
                    except ConnectionResetError:
                        break
                    if direction == 0 and client is None:
                        client = peer
                    if client is None or (direction == 0 and peer != client):
                        continue
                    now = time.perf_counter()
                    # Account for the IPv4 and UDP headers on the bottleneck.
                    finish = max(now, available_at[direction]) + (len(packet) + 28) * 8 / bit_rate
                    if finish - now <= queue_limit_seconds:
                        available_at[direction] = finish
                        queues[direction].append((finish + one_way_delay, packet))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("proxy_port", type=int)
    parser.add_argument("relay_port", type=int)
    parser.add_argument("one_way_ms", type=int, choices=range(0, 501), metavar="0..500")
    parser.add_argument("mbps", type=int, choices=range(1, 101), metavar="1..100")
    args = parser.parse_args()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as front, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as back:
        front.bind(("127.0.0.1", args.proxy_port))
        back.connect(("127.0.0.1", args.relay_port))
        front.setblocking(False)
        back.setblocking(False)
        run_link(front, back, args.one_way_ms / 1000.0, args.mbps * 1_000_000)


if __name__ == "__main__":
    main()
