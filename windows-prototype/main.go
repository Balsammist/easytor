package main

import (
	"bufio"
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/netip"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"strconv"
	"strings"
	"time"
	"unicode"
)

type options struct {
	bundle, state, bridges, client string
	clientArgs                     []string
	port                           int
	timeout                        time.Duration
	direct                         bool
}

func main() {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt)
	defer stop()
	flags := flag.NewFlagSet("mostik-windows-prototype", flag.ExitOnError)
	var o options
	flags.StringVar(&o.bundle, "bundle", "", "path to a Tor Expert Bundle (default: next to Mostik.exe)")
	flags.StringVar(&o.state, "state", "", "directory for the prototype's isolated run state")
	flags.StringVar(&o.bridges, "bridges", "", "file containing Tor bridge lines")
	flags.BoolVar(&o.direct, "direct", false, "connect directly without the bundled bridge fallback")
	flags.IntVar(&o.port, "port", 9050, "local SOCKS5 port")
	flags.DurationVar(&o.timeout, "timeout", 120*time.Second, "maximum time to wait for Tor")
	flags.StringVar(&o.client, "client", "", "absolute path to an optional proxy-capable client executable")
	flags.Func("client-arg", "repeatable client argument; use {socks} for the SOCKS5 URL", func(arg string) error {
		o.clientArgs = append(o.clientArgs, arg)
		return nil
	})
	flags.Parse(os.Args[1:])
	if flags.NArg() != 0 {
		flags.Usage()
		os.Exit(2)
	}
	if err := run(ctx, o); err != nil {
		fmt.Fprintln(os.Stderr, "Mostik:", err)
		if len(os.Args) == 1 && os.PathSeparator == '\\' {
			fmt.Fprintln(os.Stderr, "Press Enter to close.")
			bufio.NewReader(os.Stdin).ReadString('\n')
		}
		os.Exit(1)
	}
}

func run(ctx context.Context, o options) error {
	if o.port < 1 || o.port > 65535 || o.timeout <= 0 || (o.direct && o.bridges != "") {
		return errors.New("specify a valid port and timeout, and select either -direct or -bridges")
	}
	if o.bundle == "" {
		exe, err := os.Executable()
		if err != nil {
			return err
		}
		o.bundle = filepath.Dir(exe)
	}
	addr := net.JoinHostPort("127.0.0.1", strconv.Itoa(o.port))
	client, err := clientCommand(o.client, o.clientArgs, addr)
	if err != nil {
		return err
	}
	tor, err := bundleProgram(o.bundle, "tor")
	if err != nil {
		return err
	}
	if o.bridges != "" {
		lines, transports, err := loadBridges(o.bridges)
		if err != nil {
			return err
		}
		fmt.Println("Connecting to Tor with the bridge file...")
		return runTor(ctx, o, addr, tor, client, lines, transports)
	}

	fmt.Println("Connecting to Tor...")
	if o.direct || o.timeout < 4*time.Second {
		return runTor(ctx, o, addr, tor, client, nil, nil)
	}
	// The released bundle includes this profile. Custom Tor bundles can omit it.
	lines, err := bundledSnowflake(tor)
	if err != nil {
		return err
	}
	if len(lines) == 0 {
		return runTor(ctx, o, addr, tor, client, nil, nil)
	}
	direct := o
	direct.timeout = min(25*time.Second, o.timeout/3)
	err = runTor(ctx, direct, addr, tor, client, nil, nil)
	if !errors.Is(err, context.DeadlineExceeded) || ctx.Err() != nil {
		return err
	}
	fmt.Println("Trying the Tor Project Snowflake bridges...")
	o.timeout -= direct.timeout
	return runTor(ctx, o, addr, tor, client, lines, []string{"snowflake"})
}

func bundledSnowflake(tor string) ([]string, error) {
	configPath := filepath.Join(filepath.Dir(tor), "pluggable_transports", "pt_config.json")
	data, err := os.ReadFile(configPath)
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var config struct {
		Bridges struct{ Snowflake []string }
	}
	if err := json.Unmarshal(data, &config); err != nil {
		return nil, fmt.Errorf("read bundled Snowflake profile: %w", err)
	}
	if len(config.Bridges.Snowflake) == 0 {
		return nil, nil
	}
	lines, transports, err := parseBridges(strings.NewReader(strings.Join(config.Bridges.Snowflake, "\n")))
	if err != nil {
		return nil, fmt.Errorf("read bundled Snowflake bridges: %w", err)
	}
	if len(transports) != 1 || transports[0] != "snowflake" {
		return nil, errors.New("bundled Snowflake profile contains another transport")
	}
	return lines, nil
}

func runTor(ctx context.Context, o options, addr, tor string, client *exec.Cmd, bridgeLines, transports []string) error {
	var lyrebird string
	if len(transports) != 0 {
		path, err := bundleProgram(o.bundle, "pluggable_transports", "lyrebird")
		if err != nil {
			return err
		}
		lyrebird, err = transportCommand(tor, path)
		if err != nil {
			return err
		}
	}
	listener, err := net.Listen("tcp4", addr)
	if err != nil {
		return fmt.Errorf("SOCKS5 port %d is unavailable: %w", o.port, err)
	}
	listener.Close()

	if o.state == "" {
		base, err := os.UserCacheDir()
		if err != nil {
			return err
		}
		o.state = filepath.Join(base, "MostikPrototype")
	}
	state, err := filepath.Abs(o.state)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(state, 0700); err != nil {
		return err
	}
	dataDir := filepath.Join(state, "data-"+strconv.Itoa(o.port))
	dir, err := os.MkdirTemp(state, "tor-")
	if err != nil {
		return err
	}
	defer os.RemoveAll(dir)

	controlFile := filepath.Join(dir, "control-port")
	cookieFile := filepath.Join(dir, "control-cookie")
	config := fmt.Sprintf("ClientOnly 1\nDataDirectory %s\nSocksPort %s\nControlPort auto\nControlPortWriteToFile %s\nCookieAuthentication 1\nCookieAuthFile %s\nSafeLogging 1\nLog notice stdout\n__OwningControllerProcess %d\n",
		torPath(dataDir), addr, torPath(controlFile), torPath(cookieFile), os.Getpid())
	for _, item := range [][2]string{{"GeoIPFile", "geoip"}, {"GeoIPv6File", "geoip6"}} {
		path := filepath.Join(o.bundle, "data", item[1])
		if info, err := os.Stat(path); err == nil && info.Mode().IsRegular() {
			absolute, err := filepath.Abs(path)
			if err != nil {
				return err
			}
			config += item[0] + " " + torPath(absolute) + "\n"
		}
	}
	if len(bridgeLines) > 0 {
		config += "UseBridges 1\n"
		if len(transports) > 0 {
			config += fmt.Sprintf("ClientTransportPlugin %s exec %s\n", strings.Join(transports, ","), lyrebird)
		}
		config += strings.Join(bridgeLines, "\n") + "\n"
	}
	configPath := filepath.Join(dir, "torrc")
	if err := os.WriteFile(configPath, []byte(config), 0600); err != nil {
		return err
	}
	process := exec.Command(tor, "-f", configPath)
	process.Dir = filepath.Dir(tor)
	process.Stdout, process.Stderr = os.Stdout, os.Stderr
	for _, entry := range os.Environ() {
		name, _, _ := strings.Cut(entry, "=")
		if !strings.HasSuffix(strings.ToUpper(name), "_PROXY") {
			process.Env = append(process.Env, entry)
		}
	}
	if err := process.Start(); err != nil {
		return fmt.Errorf("start Tor: %w", err)
	}
	exited := make(chan struct{})
	var torExit error
	go func() {
		torExit = process.Wait()
		close(exited)
	}()
	controller := &torControl{}
	defer func() {
		if controller.conn != nil {
			controller.request("SIGNAL SHUTDOWN")
			controller.conn.Close()
		}
		select {
		case <-exited:
		case <-time.After(2 * time.Second):
			process.Process.Kill()
			<-exited
		}
	}()

	readyCtx, cancel := context.WithTimeout(ctx, o.timeout)
	err = waitForTor(readyCtx, controller, controlFile, cookieFile, addr, process.Process.Pid, exited)
	cancel()
	if err != nil {
		if ctx.Err() != nil {
			return nil
		}
		select {
		case <-exited:
			return fmt.Errorf("Tor stopped before it became ready: %v", torExit)
		default:
			return err
		}
	}
	if ctx.Err() != nil {
		return nil
	}
	fmt.Printf("Ready: socks5://%s\n", addr)
	if client != nil {
		if err := client.Start(); err != nil {
			return fmt.Errorf("start client: %w", err)
		}
		go client.Wait()
	}
	select {
	case <-ctx.Done():
		return nil
	case <-exited:
		return fmt.Errorf("Tor stopped: %v", torExit)
	}
}

func clientCommand(path string, args []string, addr string) (*exec.Cmd, error) {
	if path == "" && len(args) == 0 {
		return nil, nil
	}
	if !filepath.IsAbs(path) {
		return nil, errors.New("-client must be an absolute executable path")
	}
	if status, err := os.Stat(path); err != nil || !status.Mode().IsRegular() {
		return nil, errors.New("-client must refer to an existing executable file")
	}
	replaced := false
	newArgs := make([]string, len(args))
	for i, arg := range args {
		replaced = replaced || strings.Contains(arg, "{socks}")
		newArgs[i] = strings.ReplaceAll(arg, "{socks}", "socks5://"+addr)
	}
	if !replaced {
		return nil, errors.New("at least one -client-arg must contain {socks}")
	}
	cmd := exec.Command(path, newArgs...)
	cmd.Dir = filepath.Dir(path)
	return cmd, nil
}

func bundleProgram(bundle string, parts ...string) (string, error) {
	for _, prefix := range []string{"tor", ""} {
		candidate := filepath.Join(bundle, prefix, filepath.Join(parts...))
		if os.PathSeparator == '\\' {
			candidate += ".exe"
		}
		if status, err := os.Stat(candidate); err == nil && status.Mode().IsRegular() {
			return filepath.Abs(candidate)
		}
	}
	return "", fmt.Errorf("missing %s in the selected Tor Expert Bundle", filepath.Join(parts...))
}

func torPath(path string) string {
	return strconv.Quote(filepath.ToSlash(path))
}

func transportCommand(tor, transport string) (string, error) {
	relative, err := filepath.Rel(filepath.Dir(tor), transport)
	if err != nil {
		return "", err
	}
	// Tor parses the transport command as whitespace-separated words.
	relative = filepath.ToSlash(relative)
	if strings.ContainsAny(relative, "\"#") || strings.IndexFunc(relative, unicode.IsSpace) >= 0 {
		return "", errors.New("the Tor bundle must use the standard pluggable_transports subdirectory")
	}
	if !strings.HasPrefix(relative, "../") {
		relative = "./" + relative
	}
	return relative, nil
}

func loadBridges(path string) (lines, transports []string, err error) {
	if path == "" {
		return nil, nil, nil
	}
	file, err := os.Open(path)
	if err != nil {
		return nil, nil, err
	}
	defer file.Close()
	return parseBridges(file)
}

func parseBridges(input io.Reader) (lines, transports []string, err error) {
	scanner := bufio.NewScanner(io.LimitReader(input, (1<<20)+1))
	seen := make(map[string]bool)
	total := 0
	for n := 1; scanner.Scan(); n++ {
		line := strings.TrimSpace(strings.TrimPrefix(scanner.Text(), "\ufeff"))
		total += len(scanner.Bytes()) + 1
		if total > 1<<20 {
			return nil, nil, errors.New("bridge file exceeds 1 MiB")
		}
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		line = strings.TrimSpace(strings.TrimPrefix(line, "Bridge "))
		if strings.ContainsAny(line, "\"\\#") || strings.IndexFunc(line, unicode.IsControl) >= 0 {
			return nil, nil, fmt.Errorf("invalid characters on bridge line %d", n)
		}
		fields := strings.Fields(line)
		if len(fields) == 0 {
			return nil, nil, fmt.Errorf("empty bridge on line %d", n)
		}
		bare := fields[0]
		switch fields[0] {
		case "obfs4", "webtunnel", "snowflake", "meek_lite":
			if len(fields) < 2 {
				return nil, nil, fmt.Errorf("missing endpoint on bridge line %d", n)
			}
			bare = fields[1]
			if !seen[fields[0]] {
				seen[fields[0]] = true
				transports = append(transports, fields[0])
			}
		}
		ep, err := netip.ParseAddrPort(bare)
		if err != nil || ep.Port() == 0 {
			return nil, nil, fmt.Errorf("invalid endpoint on bridge line %d", n)
		}
		lines = append(lines, "Bridge "+strings.Join(fields, " "))
	}
	if err := scanner.Err(); err != nil {
		return nil, nil, err
	}
	if len(lines) == 0 {
		return nil, nil, errors.New("bridge file contains no bridge lines")
	}
	return lines, transports, nil
}

type torControl struct {
	conn   net.Conn
	reader *bufio.Reader
}

func (c *torControl) request(command string) ([]string, error) {
	c.conn.SetDeadline(time.Now().Add(time.Second))
	if _, err := fmt.Fprintf(c.conn, "%s\r\n", command); err != nil {
		return nil, err
	}
	var result []string
	for i := 0; i < 32; i++ {
		line, err := c.reader.ReadString('\n')
		if err != nil {
			return nil, err
		}
		if strings.HasPrefix(line, "250-") {
			result = append(result, strings.TrimRight(line[4:], "\r\n"))
			continue
		}
		if line == "250 OK\r\n" {
			return result, nil
		}
		return nil, errors.New("Tor rejected a control request")
	}
	return nil, errors.New("Tor control response was too long")
}

func (c *torControl) connect(ctx context.Context, controlFile, cookieFile string, pid int) error {
	address, err := os.ReadFile(controlFile)
	if err != nil {
		return err
	}
	value, found := strings.CutPrefix(strings.TrimSpace(string(address)), "PORT=")
	endpoint, err := netip.ParseAddrPort(value)
	if !found || err != nil || endpoint.Port() == 0 || endpoint.Addr().String() != "127.0.0.1" {
		return errors.New("invalid loopback Tor control address")
	}
	cookie, err := os.ReadFile(cookieFile)
	if err != nil || len(cookie) != 32 {
		return errors.New("Tor control cookie is not ready")
	}
	dialer := net.Dialer{Timeout: time.Second}
	conn, err := dialer.DialContext(ctx, "tcp4", endpoint.String())
	if err != nil {
		return err
	}
	c.conn, c.reader = conn, bufio.NewReader(conn)
	if _, err = c.request("AUTHENTICATE " + hex.EncodeToString(cookie)); err == nil {
		var reply []string
		reply, err = c.request("GETINFO process/pid")
		if err == nil && (len(reply) != 1 || reply[0] != "process/pid="+strconv.Itoa(pid)) {
			err = errors.New("Tor control endpoint belongs to another process")
		}
	}
	if err != nil {
		conn.Close()
		c.conn, c.reader = nil, nil
	}
	return err
}

func waitForTor(ctx context.Context, control *torControl, controlFile, cookieFile, addr string, pid int, exited <-chan struct{}) error {
	ticker := time.NewTicker(300 * time.Millisecond)
	defer ticker.Stop()
	for {
		if control.conn == nil {
			control.connect(ctx, controlFile, cookieFile, pid)
		}
		if control.conn != nil {
			reply, err := control.request("GETINFO status/bootstrap-phase net/listeners/socks")
			if err == nil && torIsReady(reply, addr) && checkSOCKS(ctx, addr) == nil {
				return nil
			}
			if err != nil {
				control.conn.Close()
				control.conn, control.reader = nil, nil
			}
		}
		select {
		case <-ctx.Done():
			return fmt.Errorf("Tor did not become ready: %w", ctx.Err())
		case <-exited:
			return errors.New("Tor exited")
		case <-ticker.C:
		}
	}
}

func torIsReady(lines []string, addr string) bool {
	var complete, listener bool
	for _, line := range lines {
		if strings.HasPrefix(line, "status/bootstrap-phase=") {
			for _, field := range strings.Fields(line) {
				complete = complete || field == "PROGRESS=100"
			}
		}
		if value, found := strings.CutPrefix(line, "net/listeners/socks="); found {
			for _, field := range strings.Fields(value) {
				listener = listener || strings.Trim(field, "\"") == addr
			}
		}
	}
	return complete && listener
}

func checkSOCKS(ctx context.Context, addr string) error {
	dialer := net.Dialer{Timeout: time.Second}
	conn, err := dialer.DialContext(ctx, "tcp4", addr)
	if err != nil {
		return err
	}
	defer conn.Close()
	conn.SetDeadline(time.Now().Add(time.Second))
	if _, err := conn.Write([]byte{5, 1, 0}); err != nil {
		return err
	}
	var reply [2]byte
	if _, err := io.ReadFull(conn, reply[:]); err != nil {
		return err
	}
	if reply != [2]byte{5, 0} {
		return errors.New("local listener did not accept the expected SOCKS5 greeting")
	}
	return nil
}
