#pragma once

// Shared by the small LAN servers (HostRemote, HostCompanion): both serve one connection at a time on one thread, so a
// client that sends slowly, sends too much or breaks the listening socket must not take the server down.

#include <boost/asio.hpp>
#include <chrono>
#include <sstream>
#include <string>

namespace HostHttp
{
	constexpr size_t kMaxHead = 16384;
	constexpr auto kHeadTimeout = std::chrono::seconds(5);

	// reads the request line and headers. False if it takes longer than kHeadTimeout in total, is too large or fails. The
	// socket needs a receive timeout (SO_RCVTIMEO), the deadline is checked between reads
	inline bool ReadRequest(boost::asio::ip::tcp::socket& socket, std::string& method, std::string& target)
	{
		std::string head;
		char chunk[2048];
		const auto deadline = std::chrono::steady_clock::now() + kHeadTimeout;
		while (head.find("\r\n\r\n") == std::string::npos)
		{
			if (head.size() > kMaxHead || std::chrono::steady_clock::now() >= deadline)
				return false;
			boost::system::error_code ec;
			const size_t received = socket.read_some(boost::asio::buffer(chunk), ec);
			if (ec || received == 0)
				return false;
			head.append(chunk, received);
		}
		std::istringstream in(head);
		in >> method >> target;
		return !method.empty() && !target.empty();
	}

	// after a failed accept: opens the listening socket again (the console closes sockets of a suspended app)
	inline void Reopen(boost::asio::ip::tcp::acceptor& acceptor, unsigned short port)
	{
		using boost::asio::ip::tcp;
		boost::system::error_code ec;
		acceptor.close(ec);
		acceptor.open(tcp::v4(), ec);
		if (!ec)
			acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
		acceptor.bind(tcp::endpoint(tcp::v4(), port), ec);
		if (!ec)
			acceptor.listen(boost::asio::socket_base::max_listen_connections, ec);
	}
}
