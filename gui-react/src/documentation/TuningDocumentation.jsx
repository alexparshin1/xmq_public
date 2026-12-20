import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function TuningDocumentation() {
    return <DocumentationPage page="tuning">
            <section>
            <h4 id="tuning">Tuning The System</h4>

            <p>
                XMQ itself is configured in <code>/etc/xmq/xmq_server.conf</code>, but a broker
                accepts connections from the operating system, and the stock limits of a desktop or
                minimal server are sized for a few thousand sockets. A broker holding hundreds of
                thousands of connections needs one file descriptor per connection, a large enough
                kernel accept queue for connection bursts, enough unacknowledged SYN slots, reuse
                of outbound ports in <code>TIME_WAIT</code>, and - on a network card with a single
                receive queue - steering of received packets over more than one CPU.
            </p>

            <p>
                Those limits are properties of the host, not of XMQ, and they apply to every
                process on it. When one is exhausted the kernel drops or refuses connections before
                the broker sees them: clients time out, are closed for keep-alive silence, or
                receive <code>connection refused</code> although the broker is healthy. Below
                roughly 10,000 concurrent connections the defaults are usually enough; above that,
                or when XMQ is used as a cluster node or a load-test server, plan to tune the
                host. Tune both the broker host and the client or load-generator host when both
                carry many connections.
            </p>

            <div className="userManualNote">
                These settings are host-wide and need root. XMQ starts with useful values where it
                controls them: the service unit sets <code>LimitNOFILE</code>, and the broker
                configures TCP keepalive and <code>TCP_NODELAY</code> per socket itself. It also
                warns in the log when the kernel caps its listen backlog or when a single-queue
                interface has no receive steering.
            </div>

            <h4 id="tuning-xmq-tune">Using <code>xmq_tune</code> on Linux</h4>

            <p>
                <code>xmq_tune</code> is installed with the Linux package in
                <code>/usr/local/bin</code>. It reads the live host values with{" "}
                <code>check</code>, and <code>apply</code> writes managed drop-in files, applies
                the runtime values, and prints what needs a new login or service reload. Both
                commands are idempotent: higher values already configured are preserved, and a
                file not owned by <code>xmq_tune</code> is never overwritten.
            </p>

            <pre className="userManualCode">{`xmq_tune check                       # read-only report; 0 all good, 1 drift, 2 error
sudo xmq_tune apply                  # show the planned changes and ask before applying
sudo xmq_tune apply --dry-run        # show what would change, without root
sudo xmq_tune apply --yes            # apply without asking (required when not a terminal)
sudo xmq_tune apply --interface enp0s3
`}</pre>

            <p>
                <code>check</code> prints a table of status, parameter, current value and required
                value, and exits non-zero when any requirement is missing. On a fresh Linux host it
                checks and, with <code>apply</code>, raises these values:
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Setting</th>
                    <th>Required value</th>
                    <th>Why</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>net.core.somaxconn</code></td>
                    <td><code>&gt;= 32768</code></td>
                    <td>Kernel ceiling on the listener accept queue (the kernel applies it only
                        when it is below the backlog the broker asks for)</td>
                </tr>
                <tr>
                    <td><code>net.ipv4.tcp_max_syn_backlog</code></td>
                    <td><code>&gt;= 16384</code></td>
                    <td>Room for incoming handshakes during a connection burst</td>
                </tr>
                <tr>
                    <td><code>net.ipv4.tcp_tw_reuse</code></td>
                    <td><code>1</code></td>
                    <td>Reuse local ports in <code>TIME_WAIT</code> for new outbound
                        connections. Value <code>2</code> on kernels 5.10+ restricts reuse to
                        loopback traffic</td>
                </tr>
                <tr>
                    <td>Hard <code>nofile</code> for login sessions</td>
                    <td><code>&gt;= 2000000</code></td>
                    <td>One descriptor per connection plus a handful for the process</td>
                </tr>
                <tr>
                    <td><code>xmq_server.service</code> <code>LimitNOFILE</code></td>
                    <td><code>&gt;= 2097152</code></td>
                    <td>Systemd services do not read <code>limits.d</code>; the broker unit sets
                        the service limit explicitly</td>
                </tr>
                <tr>
                    <td><code>net.core.rps_sock_flow_entries</code> and RPS on single-queue NICs</td>
                    <td><code>32768</code> per targeted interface and non-zero CPU mask</td>
                    <td>Spreads the receive path of a single-queue card over CPUs instead of one
                        saturated CPU (see below)</td>
                </tr>
                </tbody>
            </table>

            <p>
                <code>apply</code> manages these files and rewrites only its own marked versions:
            </p>

            <ul>
                <li><code>/etc/sysctl.d/99-xmq-tune.conf</code> - the socket, backlog, port-reuse
                    and RPS flow settings.</li>
                <li><code>/etc/security/limits.d/99-xmq-tune.conf</code> - soft and hard
                    <code>nofile</code> for login sessions.</li>
                <li><code>/etc/udev/rules.d/99-xmq-tune.rps.rules</code> - makes RPS survive a
                    reboot for the targeted interfaces.</li>
                <li><code>/etc/systemd/system/xmq_server.service.d/99-xmq-tune.conf</code> - added
                    only when the installed service unit has a lower <code>LimitNOFILE</code>.</li>
            </ul>

            <p>
                <code>apply</code> normally needs root. It refuses to run as an ordinary user and
                names the user it found; use <code>sudo xmq_tune apply</code> or preview with{" "}
                <code>xmq_tune apply --dry-run</code>. After applying, no reboot is needed:
                sysctl and RPS values take effect immediately, <code>nofile</code> applies to a
                new SSH login session, and a changed systemd drop-in needs{" "}
                <code>systemctl daemon-reload</code> and a restart of <code>xmq_server</code>.
                Without <code>--yes</code> the command asks for confirmation on a terminal and
                refuses to change a non-interactive host.
            </p>

            <h4 id="tuning-linux">Linux host details</h4>

            <p>
                A default Linux install is tuned for a few thousand sockets, not a few hundred
                thousand. The package also ships ready-made files for load-test hosts under
                <code>/usr/local/share/xmq/setup</code>, along with a README describing every
                symptom and <code>preflight.py</code> for checking a host. Those files cover more
                than <code>xmq_tune</code> - connection tracking, the ephemeral port range and
                test-host defaults - and can be installed as a set:
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>File</th>
                    <th>Install to</th>
                    <th>Purpose</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>sysctl.d/mqtt.conf</code></td>
                    <td><code>/etc/sysctl.d/</code></td>
                    <td>File descriptor ceiling, socket buffers, accept queue depth, TCP memory</td>
                </tr>
                <tr>
                    <td><code>sysctl.d/port_range.conf</code></td>
                    <td><code>/etc/sysctl.d/</code></td>
                    <td>Widen the ephemeral port range to 10000-65535</td>
                </tr>
                <tr>
                    <td><code>limits.d/mqtt.conf</code></td>
                    <td><code>/etc/security/limits.d/</code></td>
                    <td><code>nofile</code> for login sessions</td>
                </tr>
                <tr>
                    <td><code>modules-load.d/nf_conntrack.conf</code></td>
                    <td><code>/etc/modules-load.d/</code></td>
                    <td>Load <code>nf_conntrack</code> before <code>systemd-sysctl</code> runs</td>
                </tr>
                <tr>
                    <td><code>nftables.d/xmq-notrack.nft</code></td>
                    <td><code>/etc/nftables.d/</code></td>
                    <td>Exempt the MQTT ports from connection tracking</td>
                </tr>
                </tbody>
            </table>

            <pre className="userManualCode">{`cd /usr/local/share/xmq/setup
sudo install -m 0644 sysctl.d/mqtt.conf       /etc/sysctl.d/mqtt.conf
sudo install -m 0644 sysctl.d/port_range.conf /etc/sysctl.d/port_range.conf
sudo install -m 0644 limits.d/mqtt.conf       /etc/security/limits.d/mqtt.conf
sudo modprobe nf_conntrack
sudo sysctl --system`}</pre>

            <p>
                Then log out and back in, so the <code>nofile</code> limit applies to your shell.
                For the full load-test host setup, including the nftables service and its systemd
                unit, see <code>/usr/local/share/xmq/setup/README.md</code>.
            </p>

            <h5>The three that catch people out</h5>

            <ul>
                <li>
                    <b>One descriptor per connection, plus a handful.</b> The server idles at 17
                    descriptors, so a limit of exactly 1,000,000 fails at 999,983 connections. The
                    shipped files set 2,000,000, which leaves room.
                </li>
                <li>
                    <b>Services do not read <code>limits.d</code>.</b> That file applies to login
                    sessions only. A systemd service gets <code>DefaultLimitNOFILE</code> instead,
                    commonly 524288. The XMQ unit sets <code>LimitNOFILE</code> explicitly for this
                    reason; any unit you write yourself must do the same.
                </li>
                <li>
                    <b>A <code>ulimit -n</code> in your shell profile wins.</b> If
                    <code>~/.profile</code> or <code>~/.bashrc</code> lowers it, an unprivileged
                    process cannot raise it again, and the limit files appear to have no effect.
                </li>
            </ul>

            <p>
                Both ends need this. Every limit here is per host, and tuning only the server while
                leaving the client machine at defaults is the most common mistake. The
                <code>preflight.py</code> script in <code>/usr/local/share/xmq</code> checks a host
                and exits non-zero if a required setting is missing:
            </p>

            <pre className="userManualCode">{`./preflight.py                          # check this host as a client
./preflight.py -H broker -r server -p 1883   # check a remote server host`}</pre>

            <h5 id="receive-steering">Receive packet steering on a single-queue network card</h5>

            <p>
                A network card with one receive queue delivers every incoming packet to one CPU, and
                the kernel runs the whole IP and TCP receive path there. Under heavy load that CPU
                reaches 100% while the others idle, the card starts dropping frames, and clients
                retransmit into backoff until the server closes their sessions for a keep-alive
                timeout - although every one of them was sending. On a test host with such a card, a
                100,000 messages a second run lost 255,891 frames a second this way and never
                finished. Linux receive packet steering (RPS) spreads the work over other CPUs, and
                with it the losses fell to zero and the run completed.
            </p>

            <p>
                XMQ checks this at start-up. When a network interface its listeners use has a single
                receive queue, no steering, and the machine has more than two CPUs, the log says so
                and links here. <code>xmq_tune apply</code> sets RPS on every physical single-queue
                interface, or on the one named with <code>--interface</code>; it applies the mask
                to the running interface and writes a udev rule for the next boot. Enable it
                manually when all three of these hold:
            </p>

            <ul>
                <li>
                    <b>The card has one receive queue.</b> <code>ls /sys/class/net/eth0/queues/</code>
                    lists only <code>rx-0</code>. Cards with several queues already spread their
                    interrupts across CPUs and do not need RPS.
                </li>
                <li>
                    <b>One CPU is pinned under load.</b> While clients are connected and busy,
                    <code>mpstat -P ALL 1</code> shows <code>%soft</code> near 100 on one CPU.
                    Checking after the load has stopped shows nothing.
                </li>
                <li>
                    <b>The card is dropping frames.</b> The drop counters in
                    <code>ethtool -S eth0</code> - <code>rx_no_buffer_count</code>,
                    <code>rx_missed_errors</code> or <code>rx_fifo_errors</code>, depending on the
                    driver - grow while the load runs.
                </li>
            </ul>

            <p>
                With only the first condition, leave it off: moving packets between CPUs costs a
                little at low rates. To enable it by hand, write a mask of the CPUs to use, and
                size the flow tables so that each packet goes to the CPU where its socket is read:
            </p>

            <pre className="userManualCode">{`IF=eth0
echo 70    | sudo tee /sys/class/net/$IF/queues/rx-0/rps_cpus      # hex mask: CPUs 4, 5 and 6
echo 32768 | sudo tee /proc/sys/net/core/rps_sock_flow_entries
echo 32768 | sudo tee /sys/class/net/$IF/queues/rx-0/rps_flow_cnt`}</pre>

            <p>
                Choose CPUs that are idle under load, not the one that receives the card's interrupt
                (<code>grep eth0 /proc/interrupts</code> shows which), and on the card's NUMA node. The
                settings do not survive a reboot. Keep them with a sysctl file and a udev rule:
            </p>

            <pre className="userManualCode">{`# /etc/sysctl.d/60-rfs.conf
net.core.rps_sock_flow_entries = 32768

# /etc/udev/rules.d/60-rps.rules
ACTION=="add", SUBSYSTEM=="net", KERNEL=="eth0", ATTR{queues/rx-0/rps_cpus}="70", ATTR{queues/rx-0/rps_flow_cnt}="32768"`}</pre>

            <p>
                Or with a systemd unit, which needs no interface name: it spreads every receive queue of
                every wired card over all CPUs at boot. It suits a small machine with one card - a
                cluster node on such a host answered in 3.2 ms without it and in 0.42 ms with it, at
                50,000 messages a second.
            </p>

            <pre className="userManualCode">{`# /etc/systemd/system/rps.service
[Unit]
Description=Spread received packets over all CPUs (RPS) on NICs with a single receive queue
After=network-pre.target
Before=network.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'mask=$(printf "%%x" $(( (1 << $(nproc)) - 1 ))); for q in /sys/class/net/e*/queues/rx-*/rps_cpus; do echo $mask > $q; done'
ExecStop=/bin/sh -c 'for q in /sys/class/net/e*/queues/rx-*/rps_cpus; do echo 0 > $q; done'

[Install]
WantedBy=multi-user.target`}</pre>

            <pre className="userManualCode">{`sudo systemctl daemon-reload
sudo systemctl enable --now rps.service
cat /sys/class/net/*/queues/rx-0/rps_cpus      # every CPU's bit set
sudo systemctl disable --now rps.service       # back to one CPU`}</pre>

            <h4 id="tuning-windows">Windows</h4>

            <p>
                Windows does not have Linux <code>sysctl.d</code>, <code>limits.d</code>, login
                <code>nofile</code> limits or RPS, and <code>xmq_tune</code> is not built for
                Windows. Most per-connection tuning is handled by XMQ itself: the broker sets{" "}
                <code>TCP_NODELAY</code> and configures TCP keepalive per socket with{" "}
                <code>WSAIoctl(SIO_KEEPALIVE_VALS)</code>. Windows also has no
                <code>somaxconn</code> registry setting used by the broker, and the service install
                sets no descriptor quota.
            </p>

            <p>
                Two host details are still worth checking on Windows:
            </p>

            <ul>
                <li>
                    <b>Receive side scaling (RSS).</b> A network adapter with a single receive queue
                    sends all inbound packets to one CPU. Unlike Linux RPS, Windows has no
                    software equivalent for a single-queue card: check{" "}
                    <code>Get-NetAdapterRss</code>, and if the driver exposes several queues
                    enable them with <code>Set-NetAdapterRss</code> or the adapter's own
                    properties. If the adapter or virtual switch exposes only one queue, it
                    cannot be spread by the OS.
                </li>
                <li>
                    <b>Dynamic port range.</b> <code>netsh int ipv4 show dynamicport tcp</code>{" "}
                    shows the outbound port range. This matters for outbound connections - bridges,
                    cluster links, Redis and load-generator clients - not for a broker that only
                    accepts connections. Widen it with{" "}
                    <code>netsh int ipv4 set dynamicport tcp start=10000 num=55536</code> when
                    outbound connections are exhausted. Legacy <code>MaxUserPort</code> registry
                    tweaks are not needed and are not used.
                </li>
            </ul>

            <p>
                The Windows installer also creates the firewall exception for{" "}
                <code>xmq_server.exe</code>, so accepting MQTT and configuration-interface
                connections does not need a manual firewall rule for the default installation.
            </p>

            <h4 id="tuning-freebsd">FreeBSD</h4>

            <p>
                <code>xmq_tune</code> is Linux-only; FreeBSD uses its own sysctl and login-control
                mechanisms. XMQ checks one of them at start-up: when{" "}
                <code>kern.ipc.somaxconn</code> is lower than the listener backlog the broker asks
                for, it logs a warning naming the setting and the symptom. Put persistent values in{" "}
                <code>/etc/sysctl.conf</code>:
            </p>

            <pre className="userManualCode">{`# /etc/sysctl.conf
kern.ipc.somaxconn=32768
kern.maxfiles=2000000
kern.maxfilesperproc=2000000`}</pre>

            <p>
                File descriptor limits for login sessions and the <code>rc.d</code> service come
                from <code>/etc/login.conf</code>, not from Linux-style{" "}
                <code>limits.d</code>. Add <code>openfiles-cur</code> and{" "}
                <code>openfiles-max</code> to the class used by the <code>xmq</code> account (or{" "}
                <code>default</code>), for example <code>openfiles-max=2000000</code> and{" "}
                <code>openfiles-cur=2000000</code>, then rebuild the login database with{" "}
                <code>cap_mkdb /etc/login.conf</code> and restart the service. Existing login
                sessions keep the old limits until they log in again. The package's{" "}
                <code>rc.d</code> script runs the broker under the <code>xmq</code> account through{" "}
                <code>daemon(8)</code>, so the service inherits that class's descriptor limit.
            </p>

            <p>
                On a single-queue network interface FreeBSD spreads receive work with netisr rather
                than Linux RPS. Configure it in <code>/boot/loader.conf</code> with{" "}
                <code>net.isr.maxthreads</code>, <code>net.isr.bindthreads</code> and{" "}
                <code>net.isr.dispatch=deferred</code>. XMQ does not check netisr at start-up, so
                verify it while the broker is under load when the host has a single-queue card.
                The full Linux load-test setup files under{" "}
                <code>/usr/local/share/xmq/setup</code> are not installed on FreeBSD.
            </p>
            </section>
    </DocumentationPage>;
}
