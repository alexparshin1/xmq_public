import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function TestingDocumentation() {
    return <DocumentationPage page="testing">
            <section>
            <h4 id="testing-suite">MQTT testing suite</h4>

            <p>
                <Link to="/xmq_doc_cli_scn"><code>xmq_scn</code></Link> runs load-test scenarios
                described by JSON scenario files (.scn). It is broker-neutral: it speaks plain MQTT and can be
                pointed at Mosquitto, EMQX, NanoMQ or anything else, which is what makes its numbers
                comparable across brokers.
            </p>

            <p>
                Scenarios ship in the installed scenario directory - <code>/usr/local/share/xmq</code>
                for a system install, <code>~/.local/share/xmq</code> for a home one - grouped in
                sub-directories, and a relative <code>-s</code> path is resolved against that
                directory without searching it recursively. List them with:
            </p>

            <pre className="userManualCode">{`xmq_scn --list-scenarios`}</pre>
            <p>
                On Linux, FreeBSD and Windows,
                <Link to="/xmq_doc_cli_runner"><code>xmq_runner</code></Link> provides a terminal
                interface for running and watching scenario sets. A default Unix home installation
                puts the executable in <code> ~/.local/bin</code> and its scenario sets, .scn
                scenario files and helper scripts in
                <code> ~/.local/share/xmq/xmq_runner</code>; the Windows installer places the
                executable in <code> C:\Program Files\XMQ\bin</code> and its resources in
                <code> C:\Program Files\XMQ\share\xmq\xmq_runner</code>. The runner page lists
                the exact locations of scenario files and run files.
            </p>
            <p>
                Run files and personal scenarios live under
                <code> ~/.config/xmq/xmq_runner/</code> (<code>%USERPROFILE%\.config\xmq\xmq_runner</code>
                on Windows), and the <code>results/</code> tree lives under
                <code> ~/xmq_runner/results/</code> (<code>%USERPROFILE%\xmq_runner\results</code>
                on Windows). The benchmark account needs write access to both directories.
            </p>
            <p>
                Every run writes into a directory of its own, named by the environment, the broker,
                the version and the time it started: <code>results/raw/Bench/XMQ/1.2.1/&lt;run
                file&gt;/26-12-03-09:04/</code>. The record, <code>run.log</code> and every
                scenario's log are in that one directory, so the path the screen shows is the path
                the logs are in. A run file does not name its output directory: it is stamped when
                the run starts, and a file kept and reused next week does not point at last week's
                run. The first component is <code>Bench</code> for the home stand and
                <code>AWS</code> for a cloud run, because the two are different instruments and must
                never be filed as one series.
            </p>

            <p>
                Every run started from <code>xmq_runner</code> passes through a screen first: the
                client interface, the first source address and how many of them the run binds, and
                whether the broker is restarted before each scenario. <code>F5</code> starts,
                <code>F10</code> cancels, the arrows change the field under the cursor. The scenario
                engine is the shared <code>xmq_scn_worker</code> library, so the screen receives each
                interval as typed data instead of parsing a log the load client wrote. Each test of
                the set keeps its own live table: the name and the interval number above it are that
                test's own, and the arrows reach the tests that already finished while the run goes
                on.
            </p>

            <pre className="userManualCode">{`  interface                  enp87s0  (link up)
  first address              10.1.1.150
  addresses                  29
  range      10.1.1.150 .. 10.1.1.178      present 0 of 29, created on start
  restart broker             no
  ssh thinker11: passwordless`}</pre>

            <p>
                Only ports that carry a cable are offered, and the source addresses are created as
                the first thing <code>F5</code> does, from the values on the screen. Only the
                addresses the tool created are removed when it exits: a machine that already held
                some of them keeps those. The screen refuses to start with no interface carrying a
                link, or with a restart asked for and the broker host not answering ssh without a
                password; a missing address is not a refusal, because creating it is part of
                starting.
            </p>

            <p>
                The runner drives host helpers and broker control over SSH on Linux, FreeBSD and
                Windows. On Windows, <code>xmq_runner</code> uses the native console API, the
                Windows network stack (dynamic port range and secondary source addresses configured
                through <code>netsh</code>) and the Windows process APIs for the client's CPU and
                memory figures. The helper scripts run under Python and the OpenSSH client on
                <code>PATH</code>; the broker host is still controlled over SSH and its CPU and
                RSS are sampled from <code>/proc</code> on Linux or <code>ps</code> on FreeBSD.
                The load client is the same <code>xmq_scn</code> engine everywhere. A native
                Windows client is measured directly; a client inside WSL2 reaches the broker
                through a virtual adapter and NAT, so its figures are not comparable with those of
                a native client.
            </p>

            <p>
                A cluster is tested with <Link to="/xmq_doc_cli_scn_cluster"><code>xmq_scn_cluster</code></Link>:
                it runs the same scenario against a cluster while a timeline takes nodes away and
                brings them back, then checks what the cluster did about it.
            </p>

            <p>
                A scenario file names the client groups, their counts, the topics, and the pacing.
                The shipped set covers connection ramps, fan-in, fan-out, and point-to-point, at
                sizes from 10,000 to 1,000,000 connections. Writing a new one is a matter of copying
                the closest and changing the numbers.
            </p>

            <pre className="userManualCode">{`xmq_scn -s Enterprise/Point-To-Point-50K-50K-50K-50K.scn --progress
xmq_scn -s Enterprise/1M-Connections-5K-rate.scn -h broker -p 1883`}</pre>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Option</th>
                    <th>Meaning</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>-s</code>, <code>--scenario</code></td>
                    <td>Scenario file. A relative path is looked up in the current directory first,
                        then in the installed scenario directory
                    </td>
                </tr>
                <tr>
                    <td><code>-m</code>, <code>--payload-size</code></td>
                    <td>Message size, overriding the scenario</td>
                </tr>
                <tr>
                    <td><code>-r</code>, <code>--publish-rate</code></td>
                    <td>Messages per second per publisher. 0 means unpaced: as fast as possible</td>
                </tr>
                <tr>
                    <td><code>-d</code>, <code>--duration</code></td>
                    <td>How long to run</td>
                </tr>
                <tr>
                    <td><code>-q</code>, <code>--qos</code></td>
                    <td>Quality of service to publish with</td>
                </tr>
                <tr>
                    <td><code>--max-inflight</code></td>
                    <td>Cap on a publisher's un-acknowledged QoS 1/2 backlog, so it throttles against
                        its own round-trip time rather than publishing blindly at the configured rate.
                        The value is announced to the broker at CONNECT; the default is 128. A
                        scenario file's <code>max_inflight_messages</code> is overridden only when
                        this option is typed; 0 also means the default, not "stay silent"
                    </td>
                </tr>
                <tr>
                    <td><code>--id-prefix</code></td>
                    <td>Client id prefix, so several client hosts don't collide</td>
                </tr>
                <tr>
                    <td><code>--progress</code></td>
                    <td>Show a progress bar</td>
                </tr>
                <tr>
                    <td><code>--output</code></td>
                    <td><code>terminal</code> for the progress bar, the same as <code>--progress</code>;
                        <code>runner</code> for no bar and one machine-readable <code>INTERVAL</code>
                        line per completed interval instead - start, sample count, average latency,
                        p95, p99, delivered rate, and the client's own CPU and memory. Intended for
                        a program that starts the run and shows its progress live. The two cannot be
                        combined: the bar and the lines share one stdout.
                    </td>
                </tr>
                </tbody>
            </table>

            <p>
                Reaching the larger sizes needs the tuning above on both hosts, and enough source
                addresses on the client: a connection is identified by its source address and port,
                so one address runs out of ports long before a million connections. The tested
                1,000,000-connection runs used 30 client addresses, about 33,000 connections each.
                The <code>make_ip_addresses.py</code> helper in the same directory adds them, and
                <code>remove_ip_addresses.py</code> takes them away again:
            </p>

            <pre
                className="userManualCode">{`./make_ip_addresses.py -s <first three octets> -p <prefix> -f <first host octet> -c 29`}</pre>

            <p>
                Scenarios spread their clients across whatever addresses the host has, so the
                <code>--id-prefix</code> option keeps client ids distinct when several client
                machines drive the same broker.
            </p>

            <div className="userManualNote">
                Run the load generator on a different machine from the broker. Sharing a host means
                measuring the two competing for the same cores, which flatters neither.
            </div>
            </section>
    </DocumentationPage>;
}
