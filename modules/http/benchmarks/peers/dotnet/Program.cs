using System.Diagnostics;
using System.Net;
using System.Net.Security;
using System.Security.Cryptography.X509Certificates;

var version = args[0] == "1" ? HttpVersion.Version11 : HttpVersion.Version20;
var streaming = args.Length == 8 && args[7] == "stream";
var secure = args.Length >= 7 && args[6] != "-";
var scheme = secure ? "https" : "http";
var url = new Uri($"{scheme}://127.0.0.1:{args[1]}/bench");
var payload = new byte[args.Length >= 7 ? int.Parse(args[5]) : 32];
for (int i = 0; i < payload.Length; i += 32)
{
    "0123456789abcdef0123456789abcdef"u8.CopyTo(payload.AsSpan(i));
}
int warmup = int.Parse(args[2]), iterations = int.Parse(args[3]);
using var handler = new SocketsHttpHandler { UseProxy = false, UseCookies = false, AllowAutoRedirect = false };
using var root = secure ? X509Certificate2.CreateFromPem(File.ReadAllText(args[6])) : null;
SslStream transport = null;
if (secure)
{
    handler.PlaintextStreamFilter = (context, _) =>
    {
        transport = (SslStream)context.PlaintextStream;
        return ValueTask.FromResult(context.PlaintextStream);
    };
    handler.SslOptions.CertificateChainPolicy = new X509ChainPolicy
    {
        TrustMode = X509ChainTrustMode.CustomRootTrust,
        CustomTrustStore = { root },
        RevocationMode = X509RevocationMode.NoCheck
    };
}
using var client = new HttpClient(handler) { Timeout = Timeout.InfiniteTimeSpan };
var width = args.Length > 4 ? int.Parse(args[4]) : 1;
if (streaming && width != 1)
{
    throw new ArgumentException("streaming requires one request at a time");
}
var buffer = streaming ? new byte[64 * 1024] : null;
async Task Get()
{
    using var request = new HttpRequestMessage(HttpMethod.Get, url)
    {
        Version = version, VersionPolicy = HttpVersionPolicy.RequestVersionExact
    };
    request.Headers.Add("Accept", "*/*");
    using var response = await client.SendAsync(request, HttpCompletionOption.ResponseHeadersRead);
    if (response.Version != version || response.StatusCode != HttpStatusCode.OK)
    {
        throw new InvalidDataException("unexpected response");
    }
    if (streaming)
    {
        using var body = await response.Content.ReadAsStreamAsync();
        int offset = 0, count;
        while ((count = await body.ReadAsync(buffer)) != 0)
        {
            if (count > payload.Length - offset ||
                !buffer.AsSpan(0, count).SequenceEqual(payload.AsSpan(offset, count)))
            {
                throw new InvalidDataException("bad streamed bytes");
            }
            offset += count;
        }
        if (offset != payload.Length)
        {
            throw new InvalidDataException("short stream");
        }
    }
    else
    {
        var bytes = await response.Content.ReadAsByteArrayAsync();
        if (!bytes.AsSpan().SequenceEqual(payload))
        {
            throw new InvalidDataException("bad body");
        }
    }
}

var samples = new double[iterations];
long start = 0;
for (int i = -warmup; i < iterations; i++)
{
    var before = Stopwatch.GetTimestamp();
    if (i == 0)
    {
        start = before;
    }
    if (width == 1)
    {
        await Get();
    }
    else
    {
        var wave = new Task[width];
        for (int j = 0; j < width; j++)
        {
            wave[j] = Get();
        }
        await Task.WhenAll(wave);
    }
    if (i >= 0)
    {
        samples[i] = Stopwatch.GetElapsedTime(before).TotalMicroseconds;
    }
}
var elapsed = Stopwatch.GetElapsedTime(start).TotalSeconds;
// Dispose alone can close TCP without sending the TLS close_notify.
if (secure)
{
    await transport.ShutdownAsync();
}
Array.Sort(samples);
Console.WriteLine(FormattableString.Invariant(
    $"{iterations * width / elapsed:F2} {samples[iterations / 2 - 1]:F2} {samples[iterations * 99 / 100 - 1]:F2}"));
return 0;
