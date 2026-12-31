import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function XmqScnDocumentation() {
    return <DocumentationPage page="cli_scn">
        <p>
            The <code>xmq_scn</code> utility is the scenario engine for MQTT load testing. It runs
            scenarios described by JSON scenario files (.scn), covering connection ramps, fan-in, fan-out, and
            point-to-point patterns at sizes from 10,000 to 1,000,000 connections.
        </p>
        <section>
            <h2>Usage</h2>
            <p><code>xmq_scn [options] -s &lt;scenario-file&gt;</code></p>
        </section>
        <section>
            <h2>Examples</h2>
            <pre className="userManualCode">{`# Run a point-to-point scenario:
xmq_scn -s Enterprise/Point-To-Point-50K-50K-50K-50K.scn --progress

# Run against a remote broker with 1000 publishers at 500 messages/sec:
xmq_scn -s xmq_runner/Fan-Out-5-1000-5-250K-5min.scn -h broker.example.com -p 1883

# List available scenario files, grouped by sub-directory:
xmq_scn --list-scenarios

# Override scenario parameters for a one-off run:
xmq_scn -s Enterprise/Point-To-Point-50K-50K-50K-50K.scn -r 1000 -C 500000 -d 60`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-A</code>, <code>--bind-address</code>: Local interface IP addresses to bind to, separated with comma.</li>
                <li><code>-I</code>, <code>--bind-to-interfaces</code>: Bind clients to local interface IP addresses, using round-robin. Either a comma-separated IP address list, e.g. <code>10.1.1.24,10.1.1.100</code>, or a mask selecting matching local interfaces, e.g. <code>10.1.1.1/8</code>. Use it to create more than 64K clients.</li>
                <li><code>--ack-window</code>: Maximum un-acked QoS 1/2 PUBLISHes across all publishers. Default <code>auto</code> keeps the generator closed-loop (1024 down to 16 during warm-up, then doubles while latency is flat and halves when it rises), so a broker that cannot sustain the offered rate reports its capacity instead of building an unbounded latency queue. A positive number fixes the window; <code>0</code> disables it (open-loop) for controlled experiments only.</li>
                <li><code>--cafile</code>: Path to CA certificates file.</li>
                <li><code>--cert</code>: Path to client certificate file.</li>
                <li><code>-i</code>, <code>--client-id</code>: Client id. (Default: <code>test-client</code>)</li>
                <li><code>--connect-delay</code>: Hold every connect this long before it is issued, so the wait lands inside the measured connect window. A validation hook: a run with the delay set must report percentiles moved by exactly it. 0 disables it. (Default: 0)</li>
                <li><code>--connect-intervals</code>: How many rows the connect phase reports. (Default: 10)</li>
                <li><code>-R</code>, <code>--connection-rate</code>: Client connection rate, connections per second. (Default: 0)</li>
                <li><code>-c</code>, <code>--disable-clean-session</code>: Disable clean session.</li>
                <li><code>-d</code>, <code>--duration</code>: Test duration, seconds. When set, publishing continues until the duration expires. (Default: 0)</li>
                <li><code>--encrypted</code>: Connect over TLS. Needed on its own only when no client certificate is used: a listener that does not ask for one still encrypts, and <code>--cafile</code> or <code>--cert</code>/<code>--key</code> imply this option. The encrypted listener is on a different port.</li>
                <li><code>--help</code>: Print this help.</li>
                <li><code>-h</code>, <code>--host</code>: Server hostname. (Default: <code>localhost</code>)</li>
                <li><code>--id-prefix</code>: Prepend to both publishers' and subscribers' <code>id_prefix</code> from the scenario file (unlike other overrides, this is prepended rather than replacing the scenario value, so publisher and subscriber client IDs stay distinguishable).</li>
                <li><code>-k</code>, <code>--keep-alive</code>: Keep alive seconds, 0 or omit to disable. (Default: 0)</li>
                <li><code>--key</code>: Path to client private key file.</li>
                <li><code>--list-scenarios</code>: List available scenario files, grouped by sub-directory, and exit.</li>
                <li><code>--max-inflight</code>: Maximum un-acknowledged QoS 1/2 messages in flight per client before further sends queue locally instead of going out immediately. The value is announced to the broker at CONNECT, so a broker that enforces its own limit can size its window from what the client says. Lower this to have each publisher throttle against its own ack round-trip time instead of sending at publish-rate regardless of whether the broker keeps up. A scenario file's <code>max_inflight_messages</code> applies unless this option is typed; <code>0</code> means the default, not "stay silent". (Default: 128)</li>
                <li><code>--output</code>: Who reads the progress of this run. <code>terminal</code> draws the in-place progress bar; <code>runner</code> draws no bar and instead prints one machine-readable line per closed interval. The two are exclusive. Off by default.</li>
                <li><code>-P</code>, <code>--password</code>: Password.</li>
                <li><code>-m</code>, <code>--payload-size</code>: Message size. (Default: 0)</li>
                <li><code>-p</code>, <code>--port</code>: Server port number. (Default: 1883)</li>
                <li><code>--profile</code>: Settings profile name in <code>~/.config/xmq/xmq_runner/xmq_scn.settings</code>. Defaults to <code>XMQ_SCN_PROFILE</code> when set, otherwise the file's <code>current_profile</code>.</li>
                <li><code>--progress</code>: Show a live, in-place progress bar for the connect and publish phases. Off by default; leave off when redirecting output to a file or log.</li>
                <li><code>-D</code>, <code>--property</code>: Command properties. See <a href="#connect-properties">Connect Properties</a> section below. This parameter can be specified multiple times.</li>
                <li><code>-V</code>, <code>--protocol-version</code>: Protocol version: {'{3,4,5}'}. (Default: 3)</li>
                <li><code>-C</code>, <code>--publish-count</code>: Number of messages to publish. (Default: 0)</li>
                <li><code>-r</code>, <code>--publish-rate</code>: Messages send rate per publisher, messages per second. Total scenario throughput is this rate multiplied by the publisher count. 0 means unpaced: publish as fast as possible. (Default: 0)</li>
                <li><code>-q</code>, <code>--qos</code>: Message QOS: {'{0,1,2}'}. (Default: 0)</li>
                <li><code>--result-interval</code>: How much time each reported result row covers, e.g. <code>30s</code> or <code>1m</code>. Omit to divide the run into ten intervals.</li>
                <li><code>-s</code>, <code>--scenario</code>: Scenario .scn file. An absolute path is used as is. A relative path is looked up in the current directory first, then in the installed scenario directory (<code>share/xmq</code> next to this utility's executable); that directory is not searched recursively, so name the sub-directory too, e.g. <code>Enterprise/1M-Connections-5K-rate.scn</code>. <code>--list-scenarios</code> prints the names with their sub-directories.</li>
                <li><code>-n</code>, <code>--sessions</code>: Number of sessions to connect. (Default: 1)</li>
                <li><code>--show-counters</code>: Show progress counters.</li>
                <li><code>--show-counters-csv</code>: Show progress counters in CSV format.</li>
                <li><code>--subscribe-rate</code>: Pace subscription setup only; 0 keeps the existing unpaced setup. (Default: 0)</li>
                <li><code>--subscribe-timeout</code>: Wait for SUBACKs during setup; does not change the publication measurement. (Default: 30)</li>
                <li><code>--subscriber-host</code>: Broker the subscribers connect to, when it differs from the publishers'. Used to test bridging. Defaults to the scenario's server.</li>
                <li><code>--subscriber-port</code>: Port of the subscribers' broker. Defaults to the scenario's server port.</li>
                <li><code>-L</code>, <code>--url</code>: Session URL. Possible example is <code>mqtt://user:password@127.0.0.1:1884/topic1</code>.</li>
                <li><code>--use-cpu-affinity</code>: Confine this client to the CPUs worth running on: the fastest cores where a machine has more than one kind, and one thread per core where a core carries two. By default CPU scheduling is left entirely to the OS.</li>
                <li><code>-u</code>, <code>--username</code>: User name.</li>
                <li><code>--verbose</code>: Print full detail (e.g. every bound local interface address) instead of a concise summary.</li>
                <li><code>--version</code>: Print the version and exit.</li>
                <li><code>--warmup</code>: Run the same clients, topics and rate for this long before measurement starts, so the reported window does not begin with a cold broker. Samples and counts from the warm-up are discarded. 0 disables it. (Default: 30)</li>
            </ul>
        </section>
        <section>
            <h2 id="connect-properties">Connect Properties</h2>
            <p>
                The following properties can be provided with <code>-D</code> (or <code>--property</code>) arguments:
            </p>
            <ul>
                <li><code>authentication-data</code> (binary data - note treated as a string)</li>
                <li><code>authentication-method</code> (UTF-8 string pair)</li>
                <li><code>maximum-packet-size</code> (32-bit unsigned integer)</li>
                <li><code>receive-maximum</code> (16-bit unsigned integer)</li>
                <li><code>request-problem-information</code> (8-bit unsigned integer)</li>
                <li><code>request-response-information</code> (8-bit unsigned integer)</li>
                <li><code>session-expiry-interval</code> (32-bit unsigned integer, note use <code>-x</code> instead)</li>
                <li><code>topic-alias-maximum</code> (16-bit unsigned integer)</li>
                <li><code>user-property</code> (UTF-8 string pair)</li>
            </ul>
        </section>
        <section>
            <h2>Scenario Files</h2>
            <p>
                Scenarios ship in the installed scenario directory - <code>/usr/local/share/xmq</code>
                for a system install, <code>~/.local/share/xmq</code> for a home one - grouped in
                sub-directories: <code>Basic</code>, <code>Bridges</code>, <code>Enterprise</code> and
                <code>xmq_runner</code>; <Link to="/xmq_doc_cli_runner"><code>xmq_runner</code></Link>
                uses the scenario copies installed in its own resource directory. A scenario file names the client groups, their counts, the
                topics, the pacing, and optionally the broker persistence mode in
                <code>parameters.persistence</code> (<code>off</code>, <code>on</code> or
                <code>durable</code>) and its database URI in
                <code>parameters.persistence_database_uri</code>, which <code>xmq_runner</code>
                applies through <code>broker_persistent_mode.py --backend-uri</code>. The shipped set
                covers connection ramps, fan-in, fan-out, and point-to-point, at sizes from 10,000 to
                1,000,000 connections.
            </p>
        </section>
        <section>
            <h2>Settings Profiles</h2>
            <p>
                Variables referenced by a scenario are resolved from the selected profile in
                <code>~/.config/xmq/xmq_runner/xmq_scn.settings</code>, a JSON object with
                <code>current_profile</code> and a <code>profiles</code> array of named objects.
                Select a profile with <code>--profile NAME</code>, else <code>XMQ_SCN_PROFILE</code>,
                else the file's <code>current_profile</code>. The old flat JSON object format is
                rejected with an error naming the file.
            </p>
        </section>
        <section>
            <h2>Notes</h2>
            <ul>
                <li>Run the load generator on a different machine from the broker. Sharing a host means measuring the two competing for the same cores, which flatters neither.</li>
                <li><code>--encrypted</code>, or either of <code>--cafile</code> and <code>--cert/--key</code>, runs the whole scenario over TLS. In that case, use the SSL port number (defaults to 8883). Otherwise, use the TCP port number (defaults to 1883).</li>
            </ul>
        </section>
    </DocumentationPage>;
}