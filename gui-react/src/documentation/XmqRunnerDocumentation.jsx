import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function XmqRunnerDocumentation() {
    return <DocumentationPage page="cli_runner">
        <p>
            <code>xmq_runner</code> is the terminal interface for selecting, running and
            watching load-test scenario sets on Linux, FreeBSD and Windows. A run executes
            in-process through the shared <code>xmq_scn_worker</code> engine (the same engine as
            <Link to="/xmq_doc_cli_scn"><code> xmq_scn</code></Link>), while the helper scripts
            around it prepare the client host, manage the broker over SSH and file the record.
        </p>
        <section>
            <h2 id="xmq-runner-usage">Usage</h2>
            <pre className="userManualCode">{`xmq_runner                            run a run file, browse past results, compare two runs
xmq_runner --edit [run-file]          fill in a run and write it
xmq_runner --run <run-file> [--once]  watch, start, stop and file
xmq_runner --run-now <run-file> [--once]
                                     choose broker/version and start
xmq_runner --run-managed <run-file>   same, printing live interval counts
xmq_runner --run-headless <run-file>  run in-process, no screen
xmq_runner --view <run-dir> [--once]  watch an existing run directory
xmq_runner --results [--once]         list filed result sets
xmq_runner --compare [ENV:]X/Y ...    compare two filed result sets`}</pre>
        </section>
        <section>
            <h2 id="xmq-runner-scenarios">Where scenario files come from</h2>
            <p>
                Scenario .scn files are installed for the runner in its own resource directory:
                <code> ~/.local/share/xmq/xmq_runner</code> for the default home installation
                (prefix <code>~/.local</code>), <code> /usr/local/share/xmq/xmq_runner</code> for
                a system installation on Unix, or
                <code> C:\Program Files\XMQ\share\xmq\xmq_runner</code> for the default
                Windows installation. In a source-tree build, the runner finds the
                <code>LoadTest</code> directory beside the executable instead.
            </p>
            <p>
                The resource directory holds the copies of <code>LoadTest/*.scn</code> installed
                by the runner component, together with the scenario sets
                <code> Scenario-Set-*.txt</code> (for example
                <code> Scenario-Set-Bench.txt</code>) and the helper scripts such as
                <code> stand_run.py</code>. The <b>Scenarios</b> field in the run form is a
                checklist: every <code>*.scn</code> in that directory, each row toggled with
                Space or Enter, and the chosen names are what the run executes. Each non-comment
                line of a set file is also a scenario file name resolved relative to that same
                resource directory; <code>.scn</code> is appended when the line omits the
                extension. Commands and arguments can include an absolute scenario path, which is
                used as is. Putting a new <code>Scenario-Set-*.txt</code> or .scn file in the
                resource directory makes it available to the runner without rebuilding it.
            </p>
            <p>
                <code>stand_run.py --set</code> takes either a set file or a list of scenario
                names separated by <code>|</code>, each without its extension - for example
                <code> --set 'Fan-Out-5-1000-5-250K-5min|500K-Connections-5000-rate'</code>. The
                list form is for ad-hoc runs; a published set stays a
                <code> Scenario-Set-*.txt</code> file, which is what the regression and readiness
                scripts name.
            </p>
            <p>
                Broker endpoint, credentials, client interface and source-address range live in
                named profiles in <code>~/.config/xmq/xmq_runner/xmq_scn.settings</code>
                (<code>%USERPROFILE%\.config\xmq\xmq_runner\xmq_scn.settings</code> on Windows),
                edited
                with <code>F6</code> from the main screen. A settings file is a JSON object with a
                <code>current_profile</code> name and a <code>profiles</code> array of named objects,
                each carrying its variable values. Run files and <code>stand_run.py</code> accept
                <code>--profile NAME</code>; when omitted, <code>XMQ_SCN_PROFILE</code> is used,
                otherwise the file's <code>current_profile</code>. The flat pre-profiles format is
                no longer accepted.
            </p>
            <p>
                A scenario marked <code>"encrypted": true</code> runs over TLS and uses the port
                named in its own <code>server.port</code> (the bench TLS scenarios use
                <code>8883</code>); plain scenarios stay on TCP port <code>1883</code>.
            </p>
        </section>
        <section>
            <h2 id="xmq-runner-run-files">Where run files are created</h2>
            <p>
                Run files, user scenarios and settings live in
                <code> ~/.config/xmq/xmq_runner</code> (<code>~/</code> overlay on the package
                scenarios and scripts). On Windows that directory is
                <code>%USERPROFILE%\.config\xmq\xmq_runner</code>. Results live in the results
                tree <code>~/xmq_runner/results</code> (<code>%USERPROFILE%\xmq_runner\results</code>
                on Windows), with filed results under <code>results/&lt;XMQ_ENV&gt;/</code> and raw
                per-run logs under <code>results/raw/&lt;XMQ_ENV&gt;/</code>; the account that
                runs the benchmarks must be able to write there.
            </p>
            <p>
                <code>xmq_runner --edit</code> writes a new run file into that user directory by
                default, named <code>&lt;YYYY-MM-DD-HHMM&gt;.run.py</code> - for example
                <code> ~/.config/xmq/xmq_runner/2026-12-18-1729.run.py</code>. Passing a
                path to <code>--edit</code> writes there instead. Run files are ordinary Python
                scripts that invoke <code>stand_run.py</code> from the resource directory with
                the selected flags, so they can be read, edited or executed by hand. The chosen
                scenarios sit in a <code>scenarios = [...]</code> array at the top of the file;
                edit that list to change the set. Older run files named <code>*.run.sh</code> or
                carrying a <code>--set</code> file are still loaded. The <b>Wait after scenario</b>
                field (the <code>--settle SECONDS</code> argument in a run file) pauses that many
                seconds after each scenario before the next one, letting client sockets leave
                <code>TIME_WAIT</code>; 0 or empty disables it.
            </p>
            <p>
                Results are kept separately from run files under
                <code>~/xmq_runner/results</code>. Each run writes to
                <code> results/raw/&lt;XMQ_ENV&gt;/&lt;broker&gt;/&lt;version&gt;/&lt;run-file&gt;/&lt;YY-MM-DD-HH:MM&gt;/</code>
                (<code>YY-MM-DD-HH-MM</code> on Windows, where a directory name cannot contain a
                colon) and filing a record places it under
                <code> results/&lt;XMQ_ENV&gt;/&lt;broker&gt;/&lt;version&gt;/</code> (for example
                <code>~/xmq_runner/results/Bench/XMQ/1.2.5/</code>). The Results screen and
                comparisons read that tree only.
            </p>
        </section>
        <section>
            <h2 id="xmq-runner-run-setup">Run setup and broker restarts</h2>
            <p>
                Starting a run asks for the broker name and version, the client interface, the
                client's source address range, and whether the broker should be restarted before
                each scenario. Only interfaces carrying a link are offered. When the broker host
                needs a password for SSH, a password field appears for that screen only and is not
                written into the run file.
            </p>
            <p>
                Before every scenario <code>xmq_runner</code> runs
                <code> broker_persistent_mode.py</code> on the broker host over SSH with the
                scenario's <code>parameters.persistence</code> value: <code>off</code>,
                <code>on</code> or <code>durable</code> (default <code>off</code> when the scenario
                omits it). A non-empty <code>parameters.persistence_database_uri</code> is passed as
                <code> --backend-uri</code>, selecting the broker's persistence database URI (for
                XMQ, <code>persistence.uri</code>); a SQL or SQLite URI with <code>on</code>
                enables persistent mode, while <code>durable</code> remains Redis-only. When
                <b>Restart broker</b> is <code>yes</code>, it also passes <code> --force-restart</code>.
                The helper changes the broker's persistence configuration and storage, and restarts
                the running service with <code> systemctl restart</code> when the persistence mode
                changes or <code>--force-restart</code> is given.
            </p>
        </section>
        <section>
            <h2 id="xmq-runner-screens">Runner screens</h2>
            <p>
                With no arguments, <code>xmq_runner</code> opens the run-file list:
                <code> Up</code>/<code>Down</code> selects, <code>F3</code> creates a run file,
                <code>F4</code> edits it, <code>F5</code> asks for the broker and version and starts
                the run, <code>F7</code> opens filed results (with <code>F6</code> to compare),
                <code>F8</code> deletes a run file and <code>F10</code> exits. In the edit form,
                <code>Tab</code> and <code>Shift+Tab</code> move between fields, focusing a text
                field puts the caret in its value and typing edits it directly, <code>F2</code>
                writes the file and <code>Esc</code> leaves without writing. The run screen shows
                one live table per scenario with the interval samples, p50/p90/p95/p99, server CPU
                and RSS; the arrow keys move between the scenarios of the set while the run
                continues.
            </p>
        </section>
        <section>
            <h2 id="xmq-runner-options">Options</h2>
            <ul>
                <li><code>--edit [run-file]</code>: Open the run-parameter form and write a run file.</li>
                <li><code>--run &lt;run-file&gt; [--once]</code>: Open the run screen for a run file; keys start, stop and file the run.</li>
                <li><code>--run-now &lt;run-file&gt; [--once]</code>: Open Run setup for a run file and start from there.</li>
                <li><code>--run-managed &lt;run-file&gt;</code>: Run in-process via <code>xmq_scn_worker</code> and print live interval counts without the TUI.</li>
                <li><code>--run-headless &lt;run-file&gt;</code>: Run in-process via <code>xmq_scn_worker</code> without a screen.</li>
                <li><code>--view &lt;run-dir&gt; [--once]</code>: Watch a run directory read-only: intervals, each scenario's <code>.block</code>, and broker status when reachable.</li>
                <li><code>--results [--once]</code>: List filed result sets under <code>results/&#123;Bench,AWS&#125;</code>.</li>
                <li><code>--compare [ENV:]&lt;broker&gt;/&lt;version&gt; [ENV:]&lt;broker&gt;/&lt;version&gt;</code>: Compare two filed result sets of the same environment.</li>
                <li><code>--once</code>: Print one plain-text status and exit, for a script or log.</li>
                <li><code>--help</code>: Print the usage summary and exit.</li>
            </ul>
        </section>
        <section>
            <h2>Notes</h2>
            <ul>
                <li><code>xmq_runner</code> runs on Linux, FreeBSD and Windows. On Windows it uses the native console API for the interface, the Windows network stack for client source addresses and host-load figures, and the same SSH broker control as on Unix; its helper scripts run under Python and the OpenSSH client on <code>PATH</code>. WSL is not required, and a native Windows client avoids the virtual adapter and NAT path of WSL2.</li>
                <li>The broker's CPU and RSS are still sampled from the broker host over SSH: Linux hosts via <code>/proc</code>, FreeBSD hosts via <code>ps</code>. The client's own CPU and RSS are read locally (on Windows with the Windows process APIs).</li>
                <li>For a cluster test with node failure and recovery, use <Link to="/xmq_doc_cli_scn_cluster"><code>xmq_scn_cluster</code></Link>.</li>
            </ul>
        </section>
    </DocumentationPage>;
}
